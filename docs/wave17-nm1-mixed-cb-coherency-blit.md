# Wave 17 W17-NM1 (Item 269): Mixed-Encoder CB Split, Color Backing Align Fix, Coherency Recovery, Native Blit `_g2NativeBuf` Support & Real-App Probes

- **Mode:** 100% offline. Zero live GPU/Metal probes, zero `sudo`, zero EFI/kext/AuxKC/NVRAM/system changes. All commands `nice -n 15` (`-j2` max). Pure userland `NVMTLDriver.bundle` changes; `kKextBuild` remains `36`.
- **Branch:** `AgnoyZ/wave17-nm1-mixed-cb-coherency-blit` from `origin/main` (`3c104f10`).
- **Audit basis:** `WAVE17-NATIVE-METAL-AUDIT.md` §1.1, §1.2, §1.4, §2, §5.1–§5.3.

## 1. Changes

### 1.1 Color-surface allocator alignment contract (I-ALIGN)

`nvmtl_vk_native_buf_create_g2_surface(size, align)` (`src/nmplugin/nvmtl_vk.c`) now accepts any power-of-two
`align >= 256` (including the 1x color planner's `align_bytes = 256`) and allocates at
`eff_align = max(align, 65536)`, validating the returned VMID-B VA against `eff_align`. Pure-C resolver:
`nvmtl_g2_surface_align_resolve()` in `src/nmplugin/nvmtl_native_driver.h` with
`NVMTL_G2_SURFACE_MIN_ALIGN = 256` and `NVMTL_G2_SURFACE_BASE_ALIGN = 65536`. Plain private 1x color textures
now receive a coherent 64 KiB-aligned `_g2NativeBuf`; the 1x color planner is unchanged.

### 1.2 Native blit `_g2NativeBuf` linear color texture support

- `nvmtl_blit_describe_g2_linear_tex2d()` (`nvmtl_pm4_gfx11_blit.{h,c}`): pure-C descriptor builder/validator
  for a plain level-0/slice-0 1x 2D `_g2NativeBuf` SW_LINEAR color plane (pitch `_g2NativePitch`, size
  `_g2NativeSize`, VA `nvmtl_vk_native_buf_va`). Fail-closed for `!is_linear`, non-2D, non-zero base
  level/slice, mip/array/MSAA/depth/compressed, unsupported format, missing VA/pitch, or bad pitch/span.
- `nvmtl_blit_describe_tex2d()` (`NVMTLObjects.m`) returns a `nvmtl_blit_backing` (native buf/VA/size/VMID-A)
  for both direct `_backBuf` linear textures and `_g2NativeBuf` planes; all four blit recording paths
  (`copyFromTexture:toBuffer:`, `copyFromBuffer:toTexture:`, `copyFromTexture:toTexture:`) use it.
- `nvmtl_native_bus_describe_texture()` accepts plain linear 1x 2D `_g2NativeBuf` planes (fail-closed for
  non-2D/mip/array/MSAA/views/IOSurface). Destination Shared `MTLBuffer` must carry `_nativeBuf`, otherwise
  the blit fails closed (`NVMTL_BLIT_FB_MISSING_GPUVA`).

### 1.3 Mixed-encoder CB split: Render G2 (IP_GFX) -> native MEC blit (IP_COMPUTE)

- Pure-C decision matrix `nvmtl_mixed_cb_decide()` / `nvmtl_mixed_cb_seq_render_then_blit()` in
  `nvmtl_native_driver.h`. Only an encoder sequence of `[render G2]*(N) + [one native MEC blit]` with both
  segments individually eligible (single-pass G2 capture or unified multi-pass G2 coordinator, no compute or
  other encoder, no prior-RADV contamination, no uncommitted predecessor, no event overflow) returns
  `NVMTL_MIXED_CB_RENDER_BLIT_CHAIN`. Every other mixed pattern returns a `FALLBACK_*` verdict and the whole
  CB stays on the untouched RADV recording with `g2_cb_mixed_encoder_fallbacks` telemetry.
- `nvmtl_native_async_submit_raw_ib_chain()` (`nvmtl_native_async.{h,c}`): atomically validates both IBs, both
  poison tables and both ring slots under the runtime lock before submitting either. The first IB (render,
  `IP_GFX`) is submitted; the second (blit, `IP_COMPUTE`) is deferred on an internal `nvmtl_native_event`
  (`wait_value = 1`). A refusal consumes no slot, submits nothing and runs no callback. A first-slot transport
  failure fails the dependent second slot without submitting it.
- `nvmtl_vk_native_render_g2_blit_chain_commit()` and
  `nvmtl_vk_native_render_multipass_blit_chain_commit()` (`nvmtl_vk.c`): validate/encode the blit IB and
  acquire blit resources before render commit; the render commit validates/encodes and acquires render
  resources before its `submit_ib` callback. Both done contexts share a refcounted `nvmtl_render_chain`:
  `nvmtl_chain_render_done` (retirement thread) signals the internal event; `nvmtl_chain_final_done` combines
  both statuses and invokes the command buffer's completion callback so `waitUntilCompleted`/handlers wait for
  the final blit. Any failure releases all BOs/SurfaceShare leases/native refs and returns to the untouched
  RADV recording. No GPU-side cross-ring packet tricks.
- `NVMTLObjects.m` records the encoder sequence (`_encSeq`) and no longer pre-latches the blit record
  ineligible for a render-first CB; non-render interleavings still fail closed (sequence classifier +
  `NVMTL_MP_FB_MIXED_UNSUPPORTED`). `renderCommandEncoderWithDescriptor:` only marks blit ineligible when a
  non-render encoder preceded it; `blitCommandEncoder` only marks multi-pass ineligible for non-render
  interleavings.

### 1.4 Recoverable overwrite-aware coherency

- `nvmtl_native_buf_coh.h`: `nvmtl_g2_coh_overwrite_recoverable()` / `nvmtl_g2_coh_overwrite_acquire()` /
  `nvmtl_g2_coh_overwrite_committed()` plus per-CB plane usage helpers
  (`nvmtl_g2_plane_action_is_full_overwrite()`, `nvmtl_g2_plane_note()`, `nvmtl_g2_plane_overwrite_ok()`).
- `NVMTLObjects.m` records per-plane usage for each G2 capture: a plane is overwrite-recoverable only when
  every attachment use is `MTLLoadActionClear` or `MTLLoadActionDontCare` + `MTLStoreActionStore`; any
  `MTLLoadActionLoad`, sampled texture, vertex/fragment buffer, resolve or overflow marks the plane unsafe.
- `nvmtl_vk.c`: `nvmtl_vk_native_render_g2_commit_ex2()` and `nvmtl_vk_native_render_multipass_commit_ex()`
  pass the plane table into the commit gates. A desynced G2 surface plane is recovered only when
  `in_flight_radv_refs == 0` and the capture overwrites it fully; the sticky desync latch clears only after
  the native clear/overwrite actually submitted (`nvmtl_vk_native_buf_g2_overwrite_commit()`), via existing
  `fill_native` (depth/stencil) or the G0 clear draw (color). `LoadActionLoad`, sampled, mixed uses and
  `in_flight_radv_refs > 0` remain fail-closed (`g2_coh_desync_rejects++`). IOSurface/SurfaceShare drawables
  remain disjoint from `_g2NativeBuf` coherency. Additive telemetry accessor
  `nvmtl_vk_native_coh_recovery_stats()` plus a one-shot diagnostic log; existing telemetry key names unchanged.

### 1.5 Real-app probes

- `tools/metal_realapp_mtkview_probe.m`: sets `view.autoResizeDrawable = NO` before `view.drawableSize` and
  prints per-frame `drawable_w/h` vs `depth_w/h` (and `drawableSize`) so frame-1 dimension parity is observable.
- `tools/metal_native_realapp_e2e_probe.m` (`--windowed`): attaches the `CAMetalLayer` to a real `NSWindow`
  content view via live-time runtime AppKit lookup (`dlopen` + `objc_msgSend`, no AppKit/QuartzCore link
  dependency), matching `metal_native_present_probe --windowed`, so `--windowed` exercises
  `window_attached=1` native present as well as `--plain-rt`. All offline modes keep `gpu_calls=0`.

## 2. Frozen contracts & safety

- **I-ALIGN:** `nvmtl_vk_native_buf_create_g2_surface()` accepts power-of-two `align >= 256`, allocates at
  `max(align, 65536)`, validates the returned VA; `nvmtl_g2_runtime_plan_surface_backing()` unchanged.
- **I-CAP:** existing `nvmtl_g2_runtime_capture_ineligible_mask()` / `nvmtl_g2_runtime_last_fail_mask()`
  signatures and exact refusal masks are unchanged.
- **I-BLIT:** `nvmtl_blit_tex2d_info` shape unchanged; `nvmtl_blit_describe_g2_linear_tex2d()` is additive.
- **Safety:** default-OFF opt-ins, critical-process guard, Wave32 interlock, auto-demotion counters and
  `kKextBuild=36` untouched. No EFI/kext/AuxKC/NVRAM/system changes. No live GPU/Metal execution performed.

## 3. Offline validation performed

All commands `nice -n 15` (`-j2` max):

- `tests/test_wave17_nm1_wiring.py` — compiles/runs `test_wave17_nm1_core.c` (I-ALIGN, `_g2NativeBuf` blit
  descriptor, mixed-CB decision matrix, overwrite policy), `test_wave17_nm1_async_chain.c` (internal-event
  ordering, atomic two-slot chain, first-submit failure) and extended `test_wave16_nm3_coherency.c`; static
  wiring checks for all new contracts and frozen invariants.
- `tests/test_wave17_nm1_probes.py` — compiles both probes offline and runs `--self-test`, `--validate-source`,
  `--dry-run`, `--dry-run --windowed`, `--dry-run --plain-rt`, `--dry-run --windowed --plain-rt`,
  `--dry-run --frames 3`; all `rc=0`, `gpu_calls=0`, `--live` without ack exits 3.
- Offline `NVMTLDriver` bundle build (`src/nmplugin/build.sh` into a temporary directory) → 0 errors; temp dir
  removed after validation.
- `make -j2 test-core`, `test-wave16-nm2`, `test-wave16-nm3`, `test-wave15-nm1`, `test-native-blit`,
  `test-native-render-multipass`, `test-wave14-nm2`, `test-native-present-closure`,
  `test-metal-native-present-probe`, `test-native-render-g2-runtime` — 0 failures.
- Privacy audit (`privacy_audit.py --diff origin/main`) — 0 violations.

## 4. Makefile test hooks (for the integration step; Makefile intentionally untouched by NM1)

Suggested additive hooks (do not conflict with W17-NM2):

```make
$(TEST_BIN_DIR)/test_wave17_nm1_core: tests/test_wave17_nm1_core.c \
        src/nmplugin/nvmtl_native_driver.h src/nmplugin/nvmtl_native_buf_coh.h \
        src/nmplugin/nvmtl_pm4_gfx11_blit.h src/nmplugin/nvmtl_pm4_gfx11_blit.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_pm4_gfx11_blit.c src/nmplugin/nvmtl_pm4_compute.c -lm -o $@

$(TEST_BIN_DIR)/test_wave17_nm1_async_chain: tests/test_wave17_nm1_async_chain.c \
        src/nmplugin/nvmtl_native_async.h src/nmplugin/nvmtl_native_async.c \
        src/nmplugin/nvmtl_pm4_compute.h src/nmplugin/nvmtl_pm4_compute.c \
        src/nmplugin/nvmtl_pm4_gfx11_tex.h src/nmplugin/nvmtl_pm4_gfx11_tex.c \
        src/nmplugin/nvmtl_native_runtime.h src/nmplugin/nvmtl_native_runtime.c Makefile | $(TEST_BIN_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
	    -fno-sanitize-recover=all -Isrc/nmplugin $< \
	    src/nmplugin/nvmtl_native_async.c src/nmplugin/nvmtl_pm4_compute.c \
	    src/nmplugin/nvmtl_pm4_gfx11_tex.c src/nmplugin/nvmtl_native_runtime.c -lpthread -lm -o $@

.PHONY: test-wave17-nm1
test-wave17-nm1: $(TEST_BIN_DIR)/test_wave17_nm1_core $(TEST_BIN_DIR)/test_wave17_nm1_async_chain
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave17_nm1_core
	ASAN_OPTIONS=detect_leaks=0 $(TEST_BIN_DIR)/test_wave17_nm1_async_chain
	python3 -B tests/test_wave17_nm1_wiring.py
	python3 -B tests/test_wave17_nm1_probes.py
```

## 5. Live 780M acceptance targets (owner-gated, not run in this task)

- `realapp --plain-rt`: `g2=1/0`, `g2_cb_native=1`, `g2_cb_mixed_encoder_fallbacks=0`, `blit_native_ok=1`,
  `blit_native_fallbacks=0`, `g2_coh_radv_boundaries=0`, pixel-exact within tolerance.
- `metal_realapp_mtkview_probe --live`: `g2=8/0`, `g2_coh_desync_rejects=0`, `g2_coh_radv_boundaries=0`,
  `present_native_ok=8`, frame-1 `drawable_w/h == depth_w/h`.
- `realapp --windowed`: `g2=9/0`, `present_native_ok=8` (`window_attached=1`), `surfshare_live_end=0`.
- Regressions: existing G2 22-scene probe `g2=34/4` identical buckets, shadow-diff exact, 0 faults,
  `NVMTL_COMPUTE_WAVE_SIZE=32` / `RADV_PERFTEST` / scoped `NVMTL_ALLOW_NN` interlock unchanged.
