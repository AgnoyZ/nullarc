# Native Render G1 — Metal Runtime Opt-In Offscreen Wiring, Graphics ABI v2 & Metal API Probe (Item 166)

**Status:** Offline-complete. Runtime opt-in G1a offscreen wiring, Graphics ABI v2 VS/PS compiler hook, all five GFX11 hardware-invariant validators, structured telemetry counters, MIT Metal API probe (`--dry-run` / gated `--live`), pure-C11 ASan+UBSan unit suite, and offline probe test are implemented and verified with **zero live system mutations, zero GPU submissions, and zero live Metal device opens**. `NVMTL_RENDER_BACKEND` unset (or anything other than exact `native`) keeps 100% of render passes on the existing RADV path with zero behavioral change.

Builds on:
- `src/nmplugin/nvmtl_native_render_g1_plan.{h,c}` — G1 eligibility classifier and fail-closed fallback bitmask.
- `src/nmplugin/nvmtl_native_render_g1_exec.{h,c}` — standalone G1a/G1b PM4 executor and `nvmtl_g1_exec_encode_pass()`.
- `src/nmplugin/nvmtl_native_render_g1_shadow.{h,c}` and `docs/NATIVE-RENDER-G1B-SHADOW-WIRING.md` — shadow-mode capture and classification.
- `src/nmplugin/nvmtl_air_nir_loader.{h,c}` — Graphics ABI v2 `nvmtl_air_nir_compile_graphics()` (itself default-OFF behind `NVMTL_AIR_GRAPHICS_COMPILER=nir`).
- `src/nmplugin/nvmtl_native_async.{h,c}` — raw verified IB submitter, extended with an explicit IP parameter.

---

## 1. Deliverables

| File | Purpose |
| --- | --- |
| `src/nmplugin/nvmtl_native_render_g1_runtime.h` | Pure-C11 public surface: strict opt-in gate, telemetry, Graphics ABI v2 compiler hook, five GFX11 invariant validators, per-encoder capture API, and encode/submit bridge. Zero Objective-C/Vulkan/Mesa/IOKit dependencies. |
| `src/nmplugin/nvmtl_native_render_g1_runtime.c` | Runtime implementation: gate parser, atomic telemetry counters, default hook calling `nvmtl_air_nir_compile_graphics()`, VS/PS/IB validators, Metal capture mirror, and `nvmtl_g1_runtime_encode_and_submit()`. |
| `src/nmplugin/NVMTLObjects.{h,m}` | Minimal opt-in capture hooks: per-encoder G1a capture state, pass/attachment/pipeline/buffer/texture/sampler/viewport/scissor/draw mirroring, and command-buffer commit attempt before the untouched RADV path. |
| `src/nmplugin/nvmtl_vk.c`, `src/nmplugin/nvmtl_native_driver.h` | `nvmtl_vk_native_render_optin_process()` (cached strict gate) and `nvmtl_vk_native_render_commit()`: opens the native transport, allocates the GFX11 attribute ring / Set-0 T#+S# table, acquires VMID B native buffers, encodes/submits on `NVMTL_PM4_IP_GFX`, and fails closed to RADV on any refusal. |
| `src/nmplugin/nvmtl_native_async.{h,c}` | Adds `nvmtl_native_async_submit_raw_ib_ip(..., nvmtl_pm4_ip_type ip, ...)`; existing `nvmtl_native_async_submit_raw_ib()` remains a wrapper selecting `NVMTL_PM4_IP_COMPUTE`. Render passes submit on `NVMTL_PM4_IP_GFX`. |
| `src/nmplugin/build.sh`, `Makefile` | Links `nvmtl_native_render_g1_runtime.c` into the driver bundle and adds the offline ASan+UBSan runtime test target. |
| `tests/test_native_render_g1_runtime.c` | Pure-C11 ASan+UBSan unit suite (**301 assertions**) covering the runtime gate, telemetry, all five GFX11 invariants, capture helpers, encode/submit hits, and the fail-closed fallback matrix. |
| `tools/metal_native_render_g1_probe.m` | MIT offscreen Metal API probe: `solid_quad`, `textured_quad`, `rounded_rect_clip` (BGRA8 64x64, pixel-exact verification), `--help`, `--dry-run` (offline), and gated `--live --i-understand-live-gpu`. |
| `tests/test_metal_native_render_g1_probe.py` | Offline probe validation (**4 test methods**): source contract, zero-warning compilation, framework linkage, `--help` / `--dry-run` control+opt-in+kill-switch env telemetry, and `--live` refusal/usage gates. Never invokes `--live --i-understand-live-gpu`. |
| `docs/NATIVE-RENDER-G1-METAL-OPTIN.md` | This document. |

---

## 2. Strict Default-OFF Opt-In Gate

Native render execution is active **only** when all of the following hold:

1. `NVMTL_NO_NATIVE_RENDER` is not exact `"1"` (kill switch overrides everything).
2. `NVMTL_RENDER_BACKEND` is exact `"native"` (unset, `"radv"`, `"shadow"`, or any other spelling stays on RADV).
3. `NVMTL_RENDER_ALLOW_PROC` is non-empty, valid, and explicitly allowlists the exact current process basename (comma-separated exact names; wildcards are refused).

Any other combination sets `effective_mode == RADV` and `NVMTL_G1_FB_GATE_DISABLED`; the Metal layer does not allocate capture state (`_g1Cap == NULL`), does not register native render opt-in, and every render pass stays on the existing Vulkan/RADV path with zero behavioral change. `nvmtl_vk_native_render_optin_process()` caches the gate result once per process, and `nvmtl_g1_runtime_enabled()` uses an atomic cached fast path.

`NVMTL_RENDER_ALLOW_G1B=1` (exact `"1"` only) may affect classification tier, but the G1a runtime offscreen path always executes **G1a archetypes only** and fails closed to RADV for any G1b requirement (formats, blends, archetypes).

The default Graphics ABI v2 compiler hook calls `nvmtl_air_nir_compile_graphics()`, which is itself default-OFF and only selects the compiler when `NVMTL_AIR_GRAPHICS_COMPILER=nir`. Offline tests inject a mock compiler hook through `nvmtl_g1_runtime_set_graphics_compiler_hook()` and never load the live compiler dylib.

---

## 3. G1a Offscreen Runtime Scope & Fail-Closed Fallback

The offscreen runtime path executes a single render encoder in a single command buffer per pass:

- **Eligible G1a shape:** one color attachment, 64x64 (or any supported offscreen size) `BGRA8Unorm` / `RGBA8Unorm` linear buffer-backed render target, `MTLLoadActionDontCare` (or `Load`) + `MTLStoreActionStore`, no depth/stencil/MSAA/custom samples/resolve, no visibility/counter queries, no prior/following RADV encoder in the same command buffer, no blit/compute encoder, opaque blend, and `SOLID_FILL` or 1-texture `TEXTURED_QUAD` draws with triangle primitives from vertex 0, non-instanced, non-indexed.
- **Shader metadata gates:** VS compiles with wave32, NGG `s[0:1]` prefix, `s_endpgm`, valid position format, param exports, scratch consistency, attr-ring SGPRs, and 64-bit UBO BDA. Solid PS requires `user_sgprs >= 2` and `!= 4`; textured PS requires `user_sgprs >= 4`, at least one texture descriptor, and at least one sampler.
- **Uniform buffers:** bound vertex/fragment buffers must be shared native-backed `MTLBuffer`s (`newBufferWithLength:options:MTLResourceStorageModeShared`) so VMID B VAs are available; `setVertexBytes:`/`setFragmentBytes:` ring scratch buffers fail closed with `NO_VMIDB_VA`.
- **Buffer-backed surfaces:** offscreen render targets and sampled textures should be created with `[buffer newTextureWithDescriptor:offset:bytesPerRow:]` on a shared `MTLBuffer` with 256-byte aligned row pitch (`64 × 4 = 256` bytes), yielding `NVMTL_G1_TILING_LINEAR_BUFFER` and real VMID B VAs. Optimal-tiled device textures fail closed (`TILED_SURFACE` / `NO_VMIDB_VA`).
- **G1b fallback:** rounded-rect clip (`ROUNDED_RECT_CLIP`, SDF `discard_fragment`), BGR10A2Unorm/RGBA16Float targets, dual-source/constant blend color, MSAA, depth/stencil, MRT, and load-clear passes (`requires_clear_draw`) fail closed to RADV even when `NVMTL_RENDER_ALLOW_G1B=1`.

At commit (`-[NVMTLCommandBuffer nvmtlTryNativeCommit]`), a captured eligible pass is attempted once via `nvmtl_vk_native_render_commit()`. Success submits the encoded IB directly on `NVMTL_PM4_IP_GFX` and abandons the unused RADV recording. Any refusal — gate off, unsupported layout/format/blend/shader, missing VMID B VA, compiler refusal, invariant failure, transport open failure, or submit failure — returns `-1`, records the exact fallback reason, and leaves the original RADV submission untouched.

---

## 4. Five Proven GFX11 Hardware Invariants Enforced

Every VS/PS pair and the emitted IB are validated before any submission:

| # | Invariant | Validator / Enforcement |
| --- | --- | --- |
| 1 | **NGG-VS `s[0:1]` ring_offsets prefix** | `nvmtl_g1_runtime_validate_vs()` requires the first VS dword to equal `NVMTL_G1_NGG_VS_SGPR_PREFIX_DW0` (`0xBE8E010C`) and the last dword to be `s_endpgm` (`0xBFB00000`). |
| 2 | **PS `alpha_func = ALWAYS`** | `nvmtl_g1_runtime_validate_ps()` requires `DB_SHADER_CONTROL.Z_ORDER == EARLY_Z_THEN_LATE_Z` (`0x10`), `KILL_ENABLE` set iff `has_discard`, and rejects the unconditional discard dword `0x917E7E7E`. |
| 3 | **`GE_PC_ALLOC` derived from VS `rsrc4`** | `nvmtl_g1_runtime_expected_ge_pc_alloc()` returns `0` when `RSRC4.LATE_ALLOC_GS == 0`, else `OVERSUB_EN(1) | NUM_PC_LINES(255)` (`0x1FF`); `nvmtl_g1_runtime_validate_ib_invariants()` checks every emitted `GE_PC_ALLOC` write against the compiled VS metadata. |
| 4 | **Split PWS vs 64-bit fence `RELEASE_MEM`** | `nvmtl_g1_runtime_check_release_mem_split()` walks PM4 packets: every PWS-enabled `RELEASE_MEM` must have `w2..w7 == 0`, and any 64-bit fence `RELEASE_MEM` (`!PWS`, `DATA_SEL=64BIT`) must be a separate packet preceded by a PWS `RELEASE_MEM` + PWS `ACQUIRE_MEM`. |
| 5 | **`SPI_PS_INPUT_ENA/ADDR` Mesa invariant** | `nvmtl_g1_runtime_spi_ps_input_valid()` requires non-zero PERSP/LINEAR/STIPPLE selection and rejects `POS_W` without PERSP; the PS validator checks compiled `spi_ps_input_ena` / `spi_ps_input_addr` and the IB walker verifies every emitted `SPI_PS_INPUT_ENA` / `SPI_PS_INPUT_ADDR` write. |

The IB validator additionally checks 256-byte-aligned VS/PS ISA VAs, shader VA/metadata agreement, non-empty/truncated IB refusal, and scratch/register consistency. The runtime appends the two verified tail NOPs (`0xFFFF1000`) required by the async raw-IB submitter only after re-validation passes.

---

## 5. Structured Telemetry

`nvmtl_g1_runtime_stats` is lock-free/atomic and reset on explicit gate configuration when requested. `nvmtl_g1_runtime_format_stats()` emits:

```text
native_render_attempts=<n> native_render_hits=<n> native_render_fallbacks=<n>
graphics_air_nir_attempts=<n> graphics_air_nir_hits=<n> graphics_air_nir_fallbacks=<n>
fallback_reason_hist_<bit>=<n> ...
```

- `native_render_attempts/hits/fallbacks` count complete render pass encode/submit attempts (one hit per native `IP_GFX` submission, one fallback per refused pass, including pre-commit refusals).
- `graphics_air_nir_attempts/hits/fallbacks` count Graphics ABI v2 VS/PS compile attempts and invariant-checked successes/refusals.
- `fallback_reason_hist_<bit>` indexes the 22 `NVMTL_G1_FB_BIT_*` reasons (`0 = gate_disabled`, `1 = null_or_malformed`, `2 = multi_color_attach`, `3 = msaa`, `4 = depth_stencil`, `5 = tiled_surface`, `6 = unsupported_fmt`, `7 = unsupported_load_store`, `8 = unsupported_layout`, `9 = no_vmidb_va`, `10 = vmid_a_poison`, `11 = unsupported_shader`, `12 = unsupported_blend`, `13 = unsupported_sampler`, `14 = unsupported_primitive`, `15 = unsupported_raster`, `16 = framebuffer_fetch`, `17 = storage_tex_write`, `18 = visibility_or_query`, `19 = surfshare_unbound`, `20 = wave64_interlock`, `21 = barrier_overflow`).

---

## 6. MIT Metal API Probe (`tools/metal_native_render_g1_probe.m`)

The probe compiles a single MSL library with `g1_quad_vs` and three fragment shaders and runs three offscreen 64x64 `BGRA8Unorm` scenes, each in its own command buffer with a single render encoder:

| Scene | Shaders | Target / load | Expected pixels |
| --- | --- | --- | --- |
| `solid_quad` | `g1_quad_vs` + `g1_solid_fill_fs` (constant green `float4 [[buffer(0)]]`) | Buffer-backed BGRA8, `DontCare` + `Store` | 4096/4096 exact `B,G,R,A = 0,255,0,255` |
| `textured_quad` | `g1_quad_vs` + `g1_textured_quad_fs` (`texture2d<float, access::sample>`, nearest clamp-to-edge sampler, white tint `[[buffer(0)]]`) | Buffer-backed BGRA8, `DontCare` + `Store` | 4096/4096 exact column pattern `B=64+2x, G=255-4x, R=4x, A=255` |
| `rounded_rect_clip` | `g1_quad_vs` + `g1_rounded_rect_clip_fs` (SDF `discard_fragment`, fill/params `[[buffer(0..1)]]`) | Buffer-backed BGRA8, `Clear` blue + `Store` | 4096/4096 exact red SDF interior on blue background (G1b -> RADV fallback) |

CLI contract:

```sh
# Offline planning only — never calls MTLCreateSystemDefaultDevice() or any Metal entry point
./metal_native_render_g1_probe --help
./metal_native_render_g1_probe --dry-run

# Refused without the explicit acknowledgement (exit 3, gpu_calls=0)
./metal_native_render_g1_probe --live

# Gated live run (owner-approved hardware only; never run in offline CI)
NVMTL_RENDER_BACKEND=native \
NVMTL_RENDER_ALLOW_PROC=metal_native_render_g1_probe \
NVMTL_AIR_GRAPHICS_COMPILER=nir \
./metal_native_render_g1_probe --live --i-understand-live-gpu
```

Run the same probe without any `NVMTL_RENDER_*` variables for the RADV control comparison; the opt-in run exercises the native G1a path for `solid_quad` and `textured_quad` while `rounded_rect_clip` is expected to fall back to RADV (G1b) and still verify pixel-exact. `--dry-run` prints the active `NVMTL_RENDER_BACKEND`, `NVMTL_RENDER_ALLOW_PROC`, `NVMTL_NO_NATIVE_RENDER`, `NVMTL_RENDER_ALLOW_G1B`, and `NVMTL_AIR_GRAPHICS_COMPILER` values plus `render_mode=control|optin` and `gpu_calls=0 state=skipped`.

Exit codes: `0` pass/help/dry-run, `1` pixel mismatch, `2` usage error, `3` `--live` refused without `--i-understand-live-gpu`, `4` Metal setup/runtime failure.

---

## 7. Offline Build & Verification (0 GPU Submissions)

All commands below are strictly offline (`nice -n 15`, `-j2` for Make targets):

```sh
# 1. Pure-C11 runtime compile + ASan+UBSan unit suite (301 assertions, 0 GPU submissions)
nice -n 15 make -j2 check-native-render-g1-runtime-compile test-native-render-g1-runtime

# 2. Existing native compute / nmplugin compile checks
nice -n 15 make -j2 check-native-compute-compile test-native-compute-backend check-nmplugin-compile

# 3. Full driver bundle build (verify 0 new warnings, then remove generated artifacts)
nice -n 15 sh src/nmplugin/build.sh > /tmp/nvmtl_build.log 2>&1
rm -rf src/nmplugin/NVMTLDriver.new src/nmplugin/build /tmp/nvmtl_build.log

# 4. Offline probe compile + contract/CLI tests (0 Metal calls, never runs --live with ack)
python3 -B tests/test_metal_native_render_g1_probe.py

# 5. Privacy audit (must report 0 violations)
python3 .github/scripts/privacy_audit.py --diff origin/main
```

Verified offline results for this change:

- `test_native_render_g1_runtime`: **301 passed, 0 failed** (gate contract, telemetry, five GFX11 invariants, split `RELEASE_MEM`, capture helpers, encode/submit hits, and fail-closed matrix).
- `check-native-render-g1-runtime-compile`: **OK** (2 pure-C11 TUs, `-Wall -Wextra -Werror`, 0 warnings).
- `check-native-compute-compile`: **OK** (8 translation units, no warnings).
- `test-native-compute-backend`: **OK (4403 checks)**; `test_native_compute_zerocopy`: **OK (333 checks)**.
- `check-nmplugin-compile`: **OK** (syntax-only, no bundle written).
- `src/nmplugin/build.sh`: **OK**, `built NVMTLDriver.new`, **0 new warnings** (pre-existing warnings unchanged).
- `test_metal_native_render_g1_probe.py`: **4 tests OK** (zero-warning clang compile, Metal/Foundation-only linkage, `--help`/`--dry-run` offline, `--live` refusal exit 3, usage errors exit 2).
- Privacy audit: **0 violations**.

---

## 8. Safety & Rollback

- The probe and all unit tests are standalone offline binaries; none of the offline commands opens a Metal device, submits a GPU command, or touches `/System`, `/Library`, `NVMTLDriver.bundle`, `NMTrustList.kext`, `nvrm610.conf`, EFI, AuxKC, or NVRAM.
- `--live --i-understand-live-gpu` is strictly owner-approved hardware acceptance work and must never be run by automated offline CI. On any failure, stop immediately, keep the driver bundle untouched, and fall back to RADV by unsetting `NVMTL_RENDER_BACKEND` (or setting `NVMTL_NO_NATIVE_RENDER=1`).
- Build identity invariants are unchanged: `kKextBuild` remains `36`; legacy `src/phxbringup/PhxBringup.cpp` is untouched.
