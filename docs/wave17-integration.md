# Wave 17 Integration (Item 269): W17-NM1 (#224) + W17-NM2 (#225) + Cross-Track Wiring

- **Mode:** 100% offline (zero live GPU/Metal probes, zero `sudo`, zero EFI/kext/AuxKC/NVRAM/system changes).
  All commands `nice -n 15` (`-j2` max). Pure userland `NVMTLDriver.bundle`; `kKextBuild` remains `36`.
- **Branch:** `AgnoyZ/wave17-integration` from `origin/main` (`3c104f10`).
- **Merged cleanly (0 conflicts):**
  - W17-NM1 `AgnoyZ/wave17-nm1-mixed-cb-coherency-blit` (`488fe632`).
  - W17-NM2 `AgnoyZ/wave17-nm2-g2-coverage-matrix` (`44c7387f`).
- **`libnullarc_air_nir.dylib`: unchanged.** `tools/stage3_air_nir_poc/` and `nvmtl_air_nir_loader.*` have
  zero diff vs `origin/main`; the Wave 17 live upgrade is a `NVMTLDriver.bundle`-only atomic swap.

## 1. Cross-Track Wiring (gaps flagged by NM1 & NM2)

| Gap | Change | Files |
| --- | --- | --- |
| Compare samplers fail closed at S# encode | `setFragmentSamplerState:` forwards `ns->_s.desc.compare_function` (full-state normalized samplers; 0 otherwise) into `nvmtl_g2_runtime_capture_set_frag_sampler_compare()`; a nil sampler clears the slot. | `NVMTLObjects.m` |
| Explicit-format T# (R16F/RG16F/R32F/R32UInt/R32SInt/BGR10A2/sRGB/RGBA32F, linear D32F/D16) | `setFragmentTexture:` calls `nvmtl_g2_runtime_capture_set_frag_texture_ex(..., nvmtl_g2_runtime_tex_format_from_mtl(pixelFormat))`; unsupported formats map to INVALID (0) and fall back to the legacy surface-format path. | `NVMTLObjects.m` |
| 2D-array sampled textures fail closed by default | `nvmtl_g2_sampled_texture_supported_ex(..., gfx_tex_ext)` admits `MTLTextureType2DArray` only with 1 mip, 1 sample, 2..`NVMTL_G2_SURFACE_MAX_ARRAY_LAYERS` (8) layers AND `nvmtl_air_nir_gfx_tex_ext_enabled()` (exact `NVMTL_AIR_COMPILER_GFX_TEX_EXT=1` or `NVMTL_AIR_COMPILER_TEX=1`). Default OFF keeps arrays fail-closed; legacy `nvmtl_g2_sampled_texture_supported()` is unchanged. | `nvmtl_native_driver.h`, `NVMTLObjects.m` |
| Linear 2D-array VMID-B backing | `nvmtl_g2_runtime_plan_surface_backing()` returns a bounded linear 2D-array plan (`pitch = align(width*bpp,256)`, `slice_stride = pitch*height`, `array_length = layers`, `primary_bytes = slice_stride*layers <= 64 MiB`); depth arrays / mip / MSAA / >8 layers / >64 MiB stay refused. `NVMTLDevice.m` gates allocation on the same opt-in, validates `slice_stride` (256B aligned), stores `_g2NativeSliceStride`. | `nvmtl_native_render_g2_runtime.{c,h}`, `NVMTLDevice.m`, `NVMTLObjects.{h,m}` |
| CPU upload into `_g2NativeBuf` | `replaceRegion:` (2D and slice variants) also copies the uploaded region into the linear `_g2NativeBuf` host map (offset `slice*slice_stride`, row pitch `_g2NativePitch`) and calls `nvmtl_vk_native_buf_mark_cpu_upload()` so the RADV VkImage and VMID-B plane are coherent (BOTH_CLEAN) without latching a spurious RADV desync. Only level 0 / in-bounds linear planes are handled. | `NVMTLObjects.m`, `nvmtl_vk.c`, `nvmtl_native_driver.h` |
| T# slice-stride validation | Runtime encode rejects a non-zero `slice_stride_bytes` that disagrees with `row_pitch * height` (`nvmtl_g2_tex_slice_stride_ok`). | `nvmtl_native_render_g1_plan.h`, `nvmtl_native_render_g2_runtime.{c,h}` |
| 8 T# + 8 S# capture loops | Audited `NVMTLObjects.m`: no 4-slot clamp; raw Metal slot indices flow to the 8-entry runtime capture (slot >= 8 latches `frag_tex_slot_oob` / `frag_samp_slot_oob`). | `NVMTLObjects.m` |
| I-ALIGN interop | `nvmtl_g2_surface_align_resolve(256)` -> 64 KiB allocator alignment validated against the color/array plans. | `nvmtl_native_driver.h`, `NVMTLDevice.m` |

## 2. Coverage Probe Scene Texture Audit (Scenes 3, 4, 9)

| Scene | Textures | Storage / upload | Result |
| --- | --- | --- | --- |
| 3 `compare_sampler_shadow` | D32F depth RT sampled with compare samplers | Private D32F -> `_g2NativeBuf` **SW_64KB_Z_X**, written by the G2 depth pass | Compare forwarding + explicit D32F T# wired. Sampling a **tiled** SW_64KB_Z_X depth plane with the linear depth T# is outside the W16-NM2 linear-depth contract and stays fail-closed (whole CB falls back cleanly to RADV). |
| 4 `texture2d_array_sample` | 2-layer `MTLTextureType2DArray` RGBA8 sampled by slice | Shared + `replaceRegion:...slice:` | **native**: linear 2D-array `_g2NativeBuf` (pitch 256, slice_stride 16384) uploaded per slice and marked A/B coherent. |
| 9 `gfx_tex_ext_formats` | R16F/RG16F/R32F/BGR10A2/BGRA8_sRGB buffer-backed + D32F/D16 depth RTs | Color: Shared buffer-backed (`[buffer contents]` writes the VMID-B `_nativeBuf` host map); depth: Private -> SW_64KB_Z_X | Explicit-format T# for all 5 color formats wired. The two tiled depth bands stay fail-closed (same as scene 3), so the CB falls back cleanly to RADV. |

Rationale: GFX11 DB rejects `ADDR_SW_LINEAR` for Z/S surfaces (`g2_is_valid_depth_sw_mode`), and the W16-NM2
sampled-depth T# contract is explicitly linear (`NVMTL_GFX11_TEX_FMT_D32_FLOAT` / `D16_UNORM`, SW_LINEAR).
`nvmtl_g1_shadow_fill_surface()` never emits a linear descriptor for the tiled depth plane, so there is no
silent pixel corruption. Tiled sampled-depth T# support is a separate follow-up.

## 3. Frozen Contracts & Safety

- `NVMTL_AIR_COMPILER_FC` / `NVMTL_AIR_COMPILER_GFX_TEX_EXT` remain default-OFF exact `"1"` opt-ins.
- `kKextBuild=36` unchanged; legacy `PhxBringup.cpp`, `nvrm610.conf`, `app-profiles.conf`, EFI/kext/AuxKC/NVRAM
  untouched.
- Wave32 interlock (`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST`, scoped `NVMTL_ALLOW_NN`) untouched.
- `NVMTLDriver.bundle` links no AppKit (offscreen probes only).

## 4. Offline Validation

All commands `nice -n 15`, `-j2` max, zero live GPU/Metal probes, zero sudo.

- `make -j2 test-core`: **47/47 PASS**; `test-core-tsan`: **8/8 PASS (0 races)**; `test-phx-pmf`: PASS.
- `test_native_render_g2_runtime`: **951 passed, 0 failed** (offline hook) / **1177 passed, 0 failed**
  against the read-only live `/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib`; `test_native_render_g2`:
  182 passed; `test_native_render_multipass`: 288 passed; `test_native_render_g2_probe`: 235 passed.
- Wave 13/14/15/16 suites (`test-wave13-nm1`, `test-wave14-nm2`, `test-wave14e`, `test-wave14-nm1`,
  `test-wave15-nm1`, `test-wave15-nm2`, `test-wave15c`, `test-wave16-nm2`, `test-wave16-nm3`): PASS.
- Wave 17 targets: `test-wave17-nm1` (`test_wave17_nm1_core` 80/80, `test_wave17_nm1_async_chain` 39/39,
  `test_wave17_nm1_wiring.py`, `test_wave17_nm1_probes.py`), `test-wave17-nm2` (`test_wave17_nm2_g2_coverage`
  127/127, `test_wave17_nm2_g2_coverage.py`), `test-wave17-integration` (`test_wave17_integration_wiring.py`,
  `test_wave17_integration_core` 72/72): PASS.
- Full offline CI matrix (`tools/nullarc_offline_ci.py --jobs 2`): **74/74 PASS**.
- Offline `NVMTLDriver` build (`src/nmplugin/build.sh` -> `/tmp/w17-int-build`): 0 errors, no AppKit in
  `otool -L`, Wave 17 symbols present (`nvmtl_g2_runtime_capture_set_frag_texture_ex`,
  `nvmtl_g2_runtime_capture_set_frag_sampler_compare`, `nvmtl_vk_native_buf_mark_cpu_upload`).
- Probe offline modes (`metal_native_realapp_e2e_probe.m`, `metal_realapp_mtkview_probe.m`,
  `metal_wave17_coverage_probe.m`, `metal_native_render_g2_probe.m`, `metal_realapp_scenekit_probe.m`):
  `--self-test` / `--validate-source` / `--dry-run` rc=0, `gpu_calls=0`; `--live` without ack rc=3.
- Privacy audit (`python3 -B .github/scripts/privacy_audit.py` and `--diff origin/main`): 0 violations.
- Merge-fallout fixes: re-pinned `tests/test_nmplugin_descriptor_mask.py` (`nvmtl_vk.c`) and
  `tests/test_nmplugin_refresh_surface_publish.py` (`NVMTLObjects.m`) — both refresh patches still apply
  cleanly with zero context drift; updated `tests/test_native_bus_transport_init_contract.py` to the
  W17-NM2 `g2_rt_capture_latch()` contract (exact mask preserved, structured sub-reason latched).
