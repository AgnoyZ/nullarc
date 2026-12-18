# Native Compute P2B — Default `bindless-all` Integration Fix, AIR-NIR Telemetry & E2E Expansion (Item 132)

## Summary

Item 132 closes the three offline-fixable gaps identified during the live AMD Radeon 780M (`gfx1103`) 3-in-1 acceptance verification (Item 122):

1. **Default `bindless-all` integration gap in `NVMTL_COMPUTE_BACKEND=native` (`P2` Set-0 mixed textures/samplers)**:
   - `libnvmtl_translate.dylib` defaults to `bindless-all` (controlled by a process-wide `std::sync::OnceLock<bool>` reading `NVMTL_NO_BINDLESS_ALL`), translating 2D compute textures to `DescriptorSet=0 Binding=640` (address table) + `DescriptorSet=2 Binding=0` (bindless heap).
   - `nvmtl_native_abi_classify()` rejects address-table / bindless-heap SPIR-V (`NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING`) before reaching `NVMTL_NATIVE_ABI_SET0_MIXED`, leaving `dispatches_native_textures=0` unless `NVMTL_NO_BINDLESS_ALL=1` and a separate `spvcache` entry were supplied manually.
   - **Fix**: Before `libnvmtl_translate.dylib` is loaded and initialized in `nvmtl_xlate_ready()` (`src/nmplugin/NVMTLLibraryLoad.m`), `nvmtl_compute_backend_disable_bindless_all()` (`src/nmplugin/nvmtl_compute_backend.h`) automatically sets `NVMTL_NO_BINDLESS_ALL=1` when `NVMTL_COMPUTE_BACKEND=native` is active on a non-excluded process and the user has not explicitly set `NVMTL_NO_BINDLESS_ALL`.
   - **Cache key isolation**: When non-bindless mode is active, `gXlateTag` receives the `-nb` suffix (`NVMTL_XLATE_TAG_NO_BINDLESS_SUFFIX`), isolating non-bindless Set-0 `.c3.spv` and `ag1.*.nvc1` cache entries from default RADV `bindless-all` entries so the two modes never collide.
   - **Zero RADV default change**: When `NVMTL_COMPUTE_BACKEND` is unset, `radv`, or on any hard-excluded process (`WindowServer`, `loginwindow`, `CoreDisplay`, `Dock`, `WindowManager`), `NVMTL_NO_BINDLESS_ALL` is untouched and `gXlateTag` / `spvcache` keys remain byte-for-byte identical.
   - **Coexistence & stale-tag sweep**: `nvmtl_profile_spv_keep()` (`src/nmplugin/nvmtl_app_profile.h`) and `nvmtl_spvcache_drop_stale()` (`src/nmplugin/NVMTLLibraryLoad.m`) keep both `<tag>` and `<tag>-nb` sibling entries for the current translator build while continuing to drop stale entries from older translator builds.
   - **RADV fallback compatibility**: If a Set-0 translated compute shader later falls back to RADV at dispatch time (for example, an ineligible 2D texture array such as `tex_array_copy_f32`), RADV executes the Set-0 SPIR-V cleanly (verified bit-exact in Item 122 `B1-diag` with `NVMTL_NO_BINDLESS_ALL=1`).

2. **AIR-NIR `compile_failures` vs intentional capability fallback telemetry**:
   - In `nvmtl_air_nir_loader.{h,c}`, intentional fail-closed capability refusals (`opts->flags != 0` for textures/samplers/indirect, or `NULLARC_AIR_NIR_ERR_UNSUPPORTED` returned by `libnullarc_air_nir.dylib`) previously incremented `compile_failures` alongside `fallbacks`.
   - **Fix**: Added `unsupported_fallbacks` to `nvmtl_air_nir_telemetry` (appended after `dispatches_air_nir` to preserve existing field offsets). Intentional capability refusals now increment `fallbacks` and `unsupported_fallbacks` only, keeping `compile_failures == 0`. Unexpected compiler/parse/NIR/ACO/argument/sanity-gate errors continue to increment both `fallbacks` and `compile_failures`.

3. **Expanded `tools/native_compute_metal_e2e.mm`**:
   - Added `tex_sample_f32` (`texture2d<float, access::sample>` + `MTLSamplerState` nearest/clamp-to-edge) to exercise both GFX11 `T#` and `S#` descriptors in P2 native `SET0_MIXED` mode (`dispatches_native_textures >= 2`).
   - Added `const_global_f32` (`constant float kLutWeights[8]` dynamic LUT lookup) to exercise Phase 7's widened pure-buffer AIR→NIR lowering in real Metal API E2E.
   - Updated AIR-NIR E2E telemetry reporting and assertions to print `unsupported_fallbacks` and assert `compile_failures == 0` under `NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir`.

## Changed Files

- `src/nmplugin/nvmtl_compute_backend.h`: `nvmtl_compute_backend_disable_bindless_all()` and `nvmtl_compute_backend_xlate_tag_suffix()` (`-nb`).
- `src/nmplugin/nvmtl_app_profile.h`: sibling `<tag>` / `<tag>-nb` preservation in `nvmtl_profile_spv_keep()`.
- `src/nmplugin/NVMTLLibraryLoad.m`: apply non-bindless mode and `-nb` cache tag in `nvmtl_xlate_ready()` before translator initialization; preserve sibling `ag1` entries in `nvmtl_spvcache_drop_stale()`.
- `src/nmplugin/nvmtl_air_nir_loader.h`, `src/nmplugin/nvmtl_air_nir_loader.c`: separate `unsupported_fallbacks` from `compile_failures`.
- `tools/native_compute_metal_e2e.mm`: add `tex_sample_f32` (`T#` + `S#`) and `const_global_f32` (Phase 7 LUT), update native expected counts and AIR-NIR telemetry proof.
- `tests/test_native_compute_backend.c`, `tests/test_air_nir_loader.c`, `tests/test_stage3_phase5.py`: unit and integration coverage for `bindless-all` selection, `spvcache` key isolation/sweep, and `compile_failures` vs `unsupported_fallbacks`.

## Offline Verification Only

All verification for Item 132 was executed strictly offline on CPU (ASan/UBSan + compiler/link checks + Python regression suites). No live system bundles (`/Library/GPUBundles/...`, `/System/...`), `NMTrustList.kext`, `AuxKC`, or live GPU submissions were touched. Live 780M re-verification remains a separate, explicitly authorized deployment step.
