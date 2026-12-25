# Native Render G2 — Metal 3D Runtime Opt-In Offscreen Wiring, Depth/Stencil, MRT & 3D Probe (Item 171)

**Status:** Offline-complete. Native Render G2 opt-in 3D offscreen runtime wiring (VBO/IBO + D32F/D32F_S8 depth/stencil + MRT0/MRT1 + cull/winding/blend/viewport/scissor), Graphics ABI v2 compiler hook reuse, all seven GFX11 hardware-invariant checks, structured telemetry counters, synthetic MIT ObjC Metal API 3D probe (`--dry-run` / `--self-test` / `--validate-source` / gated `--live`), pure-C11 ASan+UBSan unit suite, and offline probe test are implemented and verified with **zero live system mutations, zero GPU submissions, and zero live Metal device opens**. `NVMTL_RENDER_BACKEND` unset (or anything other than exact `native`), or G2 not explicitly enabled, keeps 100% of render passes — 2D and 3D — on the existing RADV path with zero behavioral change.

Builds on:
- `src/nmplugin/nvmtl_native_render_g2.{h,c}` (PR #124) — GFX11 `gfx1103` 3D PM4 emitter (`nvmtl_g2_emit_pass()`), fail-closed eligibility classifier (`nvmtl_g2_classify_pass()`), strict CP packet validator (`nvmtl_g2_validate_ib()`), VBO/IBO V# builders, DB/MRT register emission, split PWS vs 64-bit EOP fence, and CPU software 3D rasterizer.
- `docs/NATIVE-RENDER-G1-METAL-OPTIN.md`, `src/nmplugin/nvmtl_native_render_g1_runtime.{h,c}` — strict opt-in gate contract, shared Graphics ABI v2 compiler hook (`nvmtl_air_nir_compile_graphics()`), split `RELEASE_MEM` and VS/PS invariant validators, and G1 2D runtime which remains independently selectable.
- `src/nmplugin/nvmtl_air_nir_loader.{h,c}` — Graphics ABI v2 `nvmtl_air_nir_compile_graphics()` (default-OFF behind `NVMTL_AIR_GRAPHICS_COMPILER=nir`).

---

## 1. Deliverables

| File | Purpose |
| --- | --- |
| `src/nmplugin/nvmtl_native_render_g2_runtime.h` | Pure-C11 public surface: strict default-OFF G2 opt-in gate, telemetry, Graphics ABI v2 compiler hook wrapper, per-encoder Metal 3D capture API, GFX11 G2 invariant validator (`nvmtl_g2_runtime_validate_ib_invariants()`), and encode/submit bridge. Zero Objective-C/Vulkan/Mesa/IOKit dependencies. |
| `src/nmplugin/nvmtl_native_render_g2_runtime.c` | Runtime implementation: gate parser, atomic telemetry counters, G2 shader metadata checks, 3D capture state machine, multi-draw descriptor translation, compile/register/scratch/emit/re-validate/submit pipeline, and fail-closed refusal handling. |
| `src/nmplugin/NVMTLObjects.{h,m}` | Minimal G2 opt-in capture hooks alongside the untouched G1 hooks: render pass color/depth/stencil attachments (including native VMID B VAs, pitch, load/store/resolve/clear), pipeline color formats/write masks/blend, `MTLDepthStencilState` compare/write/stencil ops/refs/masks, cull mode, front-facing winding, depth clip mode, triangle fill mode, depth bias, viewport, scissor, blend color, vertex/fragment buffer bindings + offsets + vertex strides, `setVertexBytes:`/`setFragmentBytes:`, indexed/non-indexed/indirect/patches draw capture, and command-buffer commit attempt through `nvmtl_vk_native_render_g2_commit()`. |
| `src/nmplugin/nvmtl_vk.c`, `src/nmplugin/nvmtl_native_driver.h` | `nvmtl_vk_native_render_g2_optin_process()` (cached strict G2 gate) and `nvmtl_vk_native_render_g2_commit()`: opens the native transport, allocates the GFX11 attribute ring (64 KiB-aligned, mandatory 768 KiB high-window), acquires VMID B native buffers, encodes/submits the G2 pass on `NVMTL_PM4_IP_GFX` via `nvmtl_native_async_submit_raw_ib_ip()`, and fails closed to RADV on any refusal. `nvmtl_vk_native_any_optin_process()` includes the G2 gate. |
| `src/nmplugin/build.sh`, `Makefile` | Compiles/links `nvmtl_native_render_g2.c` + `nvmtl_native_render_g2_runtime.c` into the driver bundle; adds `check-native-render-g2-runtime-compile`, `test-native-render-g2-runtime`, and `test-metal-native-render-g2-probe` targets. |
| `tests/test_native_render_g2_runtime.c` | Pure-C11 ASan+UBSan unit suite covering the gate, telemetry, compiler hook, indexed/non-indexed multi-draw, depth/stencil, MRT, dynamic `GE_PC_ALLOC`, split PWS fence, color formats/blend/write masks, cull/winding/viewport/scissor, the full fail-closed matrix, and negative invariant validator mutations. |
| `tools/metal_native_render_g2_probe.m` | Synthetic MIT ObjC Metal API 3D probe with 5 offscreen 3D scenes, offline `--dry-run` / `--self-test` / `--validate-source` (`gpu_calls=0`), and gated `--live --i-understand-live-gpu`. |
| `tests/test_metal_native_render_g2_probe.py` | Offline probe validation: source contract/license, zero-warning compile, Metal/Foundation-only linkage, offline modes under control/opt-in/kill-switch/G1-only env combinations, `--live` refusal/usage exit codes. Never invokes `--live --i-understand-live-gpu`. |
| `docs/NATIVE-RENDER-G2-METAL-OPTIN.md` | This document. |

---

## 2. Strict Default-OFF Opt-In Gate

Native Render G2 execution is active **only** when all of the following hold:

1. `NVMTL_NO_NATIVE_RENDER` is not exact `"1"` (kill switch overrides everything).
2. `NVMTL_RENDER_BACKEND` is exact `"native"` (unset, `"radv"`, `"shadow"`, or any other spelling stays on RADV).
3. `NVMTL_RENDER_ALLOW_PROC` is non-empty, valid, and explicitly allowlists the exact current process basename (comma-separated exact names; wildcards such as `*` are refused).
4. `NVMTL_RENDER_G2` is exact `"1"` (or its alias `NVMTL_RENDER_G2_ENABLE` is exact `"1"`). **G2 is independently default-OFF even when G1 native 2D is enabled**, so G1 2D and G2 3D can be validated and bisected separately.

Any other combination sets `effective_mode == RADV` and `NVMTL_G1_FB_GATE_DISABLED` (plus `NVMTL_G2_FB_GATE_OFF` in G2 telemetry on attempt); the Metal layer does not allocate G2 capture state (`_g2Cap == NULL`), does not register G2 render opt-in, and every render pass stays on the existing Vulkan/RADV path with zero behavioral change. `nvmtl_vk_native_render_g2_optin_process()` caches the gate result once per process, and `nvmtl_g2_runtime_enabled()` uses an atomic cached fast path (`nvmtl_g2_runtime_state_cached`).

| Environment | G1 native 2D | G2 native 3D | Effective mode |
| --- | --- | --- | --- |
| unset / `NVMTL_RENDER_BACKEND=radv` | off | off | RADV |
| `backend=native`, `allow_proc=<exact>` | on | off (G2 unset) | G1 only |
| `backend=native`, `allow_proc=<exact>`, `NVMTL_RENDER_G2=1` | on | **on** | G1 + G2 |
| `backend=native`, `allow_proc=<exact>`, `NVMTL_RENDER_G2_ENABLE=1` | on | **on** | G1 + G2 |
| any of the above plus `NVMTL_NO_NATIVE_RENDER=1` | off | off | RADV |

---

## 3. Supported 3D Subset & Fail-Closed Fallback

The G2 runtime offscreen path executes a single render encoder in a single command buffer per pass. Every property below must hold; anything else fails closed to RADV with an explicit telemetry reason bit and **zero GPU submission**.

**Supported 3D scope:**
- **Color attachments (1 or 2, MRT0 + optional MRT1):** buffer-backed linear `MTLTexture` surfaces (`[buffer newTextureWithDescriptor:offset:bytesPerRow:]` on a shared `MTLBuffer`) with native VMID B VAs, or (Wave 8A / W8-N2) linear host-backed IOSurface `BGRA8Unorm` targets resolved through the selector-23 VMID-B import cache with a pinned/released lease (`iosurf.is_iosurface`); synthetic VAs are never trusted and missing cache/cookie/import fails closed. Both require 256-byte-aligned GPU VA, 1..16384 px dimensions (both attachments equal size), row pitch `>= width * bpp` and 256-byte aligned, `sampleCount == 1`, no resolve texture, `loadAction` = `DontCare` or `Load`, `storeAction` = `DontCare` or `Store`, raw Metal write mask `0x1..0xF` (non-zero). Formats: `RGBA8Unorm`, `RGBA8Unorm_sRGB`, `BGRA8Unorm`, `BGRA8Unorm_sRGB`, `R8Unorm`, `RG8Unorm`, `RGBA16Float`, `RGBA32Float` (Wave 14). MSAA (`sampleCount > 1`) and resolve textures fail closed to RADV: GFX11 MSAA requires a tiled addrlib surface (`SW_64KB_R_X` + `SQ_RSRC_IMG_2D_MSAA`), so G2 rejects all MSAA with `NVMTL_G2_REJECT_MSAA_UNSUPPORTED` (Wave 14C fix #1). Pipeline color format must equal each attachment's format.
- **Blend modes (per attachment):** opaque (`blendingEnabled == NO`), `PREMUL_SRCOVER` (One / OneMinusSrcAlpha, RGB + A, op Add), `SRC_ALPHA_OVER` (SrcAlpha / OneMinusSrcAlpha RGB + One / OneMinusSrcAlpha A, op Add), and `ADDITIVE` (One / One, op Add). Any other blend op/factor fails closed.
- **Depth / stencil attachment:** `Depth32Float` (D32F), **separate** `Depth32Float` + `Stencil8` attachments (D32F_S8), or 1x depth-only `Depth16Unorm` (`Z_16`, host 16-bit plane clear; 4x and stencil combinations fail closed). GFX11 DB requires `SW_MODE=24` (`ADDR_SW_64KB_Z_X`) and 64 KiB-aligned Z and S VAs (`NVMTL_G2_DEPTH_BASE_ALIGN`). Dimensions must match the color target; `sampleCount == 1`; no resolve; load/store actions `DontCare`/`Load` and `DontCare`/`Store`. Combined interleaved `Depth32Float_Stencil8` / `Depth24Unorm_Stencil8` formats are **rejected** (`DEPTH_UNALIGNED_OR_LINEAR`) because GFX11 DB uses separate Z/S planes; linear `SW_MODE=0` or unaligned/`<64 KiB` DB VAs are likewise rejected.
- **Depth/stencil state:** depth compare function 0..7, depth write enable, depth clip mode `CLIP` or `CLAMP` (sets `PA_CL_CLIP_CNTL.ZCLIP_NEAR/FAR_DISABLE`); stencil compare 0..7, all 8 Metal stencil ops mapped to GFX11 `{KEEP, ZERO, REPLACE, INCR_CLAMP, DECR_CLAMP, INVERT, INCR_WRAP, DECR_WRAP}`, 8-bit refs (via `setStencilReferenceValue:` / `setStencilFrontReferenceValue:backReferenceValue:`), read/write masks, and independent back-face state when it differs or `_stencil` active. Stencil test requires the separate D32F_S8 attachment.
- **Rasterizer / viewport / scissor:** cull mode None/Front/Back, front-facing winding CW/CCW, viewport (finite, positive width/height, `0 <= min_depth <= max_depth <= 1`), scissor within target bounds, blend color all zero, triangle fill only (line fill rejected), depth bias disabled. Clear values (depth/stencil) are programmed into `DB_DEPTH_CLEAR`/`DB_STENCIL_CLEAR` registers.
- **Vertex / fragment buffers & draws:** vertex buffer slot 0 (shared native-backed `MTLBuffer`), fragment buffer slot 0, `UInt16` or `UInt32` IBOs on native-backed `MTLBuffer`s with aligned VA/offset and in-bounds index count; non-indexed (`DRAW_INDEX_AUTO`) and indexed (`DRAW_INDEX_2` + `SET_UCONFIG_REG_INDEX idx=2` `R_03090C_VGT_INDEX_TYPE`); topologies Point/Line/Triangle/TriangleStrip; multi-draw up to `NVMTL_G2_MAX_DRAWS` (64) with identical fixed state and shared pipeline; `instanceCount >= 1`, `baseInstance <= UINT32_MAX`, `baseVertex` in int32 range.
- **Shaders:** 1 VS + 1 PS compiled through Graphics ABI v2 (`nvmtl_air_nir_compile_graphics()`, default-OFF behind `NVMTL_AIR_GRAPHICS_COMPILER=nir`), `allow_textures=0`, Wave32, direct argument layout, zero scalar arguments, at most one buffer BDA per stage, `user_sgprs != 1`, PS `SPI_BARYC_CNTL == 0x00020000`, VS attr-ring export requires `user_sgprs >= 6`. Textures/samplers, tessellation, framebuffer fetch, storage writes, and vertex descriptors fail closed.

**Fail-closed matrix (G2 telemetry reason bits):**

| Bit | Key | Triggering conditions |
| --- | --- | --- |
| 0 | `gate_off` | G2 opt-in gate inactive: unset/`radv`/`shadow` backend, mismatched/wildcard `NVMTL_RENDER_ALLOW_PROC`, `NVMTL_RENDER_G2`/`_ENABLE` not exact `"1"` (including G1-only), or `NVMTL_NO_NATIVE_RENDER=1`. |
| 1 | `depth_unaligned_or_linear` | GFX11 DB `SW_MODE != 24` / linear `SW_MODE=0`, unaligned or `<64 KiB` Z/S VA, combined interleaved `Depth32Float_Stencil8`/`Depth24Unorm_Stencil8`, separate D32F_S8 missing a 64 KiB-aligned stencil plane, invalid/mismatched depth dims, non-finite clear depth, or core `REJECT_DEPTH_GEOMETRY`. |
| 2 | `unsupported_mrt` | 0 or >2 color attachments, pipeline declares >2 attachments, or color attachment index `>1`. |
| 3 | `unsupported_format` | Unsupported color format, pipeline format mismatch, unsupported depth format (`Depth24Unorm_Stencil8`, etc.), or unsupported stencil format. |
| 4 | `unsupported_state` | Color/depth/stencil `loadAction = Clear` (unsupported combinations), MSAA sample counts other than 1 (4x MSAA fails closed: GFX11 tiled MSAA required), invalid or non-RT0 resolve, depth/stencil resolve, non-`DontCare`/`Store` store actions, custom sample positions, array length > 1, visibility buffer or counter sampling, prior RADV encoder, >1 vertex/fragment buffer slot, unaligned/out-of-bounds/invalid color geometry or pitch, invalid write mask or blend state, depth/stencil state without attachment or invalid compare/mask/op/ref/clip mode, invalid cull/winding/viewport/scissor, requested depth/stencil mismatches, unsupported pipeline flags (tessellation, fragment fetch, storage write, vertex descriptor, sample count != 1), non-zero blend color, line fill, depth bias, indirect/patches draws, `LineStrip`/`TriangleFan` topology, invalid index type, missing/misaligned/undersized VBO/IBO, out-of-range draws/indices/base vertex, missing shader scratch alignment, invalid attribute ring, draw state/pipeline change between draws. |
| 5 | `shader_compile_reject` | Missing pipeline or empty VS/PS AIR, Graphics ABI v2 compiler hook refusal (or G2 shader metadata constraint violation: textures/samplers, >1 buffer, scalar/arg-table layout, `user_sgprs == 1`, missing attr-ring SGPRs, `SPI_BARYC_CNTL != 0x00020000`, non-Wave32). |
| 6 | `invariant_reject` | Any GFX11 hardware invariant validator refusal on compiled metadata (NGG-VS `s[0:1]` prefix, VS/PS `alpha_func`, PS unconditional discard, MRT col-format/cb-mask parity, ISA alignment) or on the emitted IB (`nvmtl_g2_runtime_validate_ib_invariants()` / emitter self-validation). |
| 7 | `null_or_malformed` | Null capture/io/result/callbacks, unfinalized capture, color attachment 1 without 0, attachment count mismatch, depth/stencil descriptor without capture, zero draws, draw overflow >64, zero vertex/index/instance count, capture poison or native-buffer overflow, IB allocation/capacity failure. |
| 8 | `io_or_submit` | ISA registration callback failure or misaligned returned VA, scratch allocation failure or undersized/unaligned scratch, or raw IB submit failure. |

At commit (`-[NVMTLCommandBuffer nvmtlTryNativeCommit]`), a captured G2 pass is attempted once via `nvmtl_vk_native_render_g2_commit()`. Success submits the encoded IB directly on `NVMTL_PM4_IP_GFX` and abandons the unused RADV recording. Any refusal — gate off, ineligible capture, unsupported layout/format/state, missing native VMID B backing, compiler refusal, invariant failure, transport open failure, or submit failure — records the exact fallback reason and leaves the original RADV submission untouched.

---

## 4. Proven GFX11 Hardware Invariants Enforced

Every G2 pass is compiled, emitted through `nvmtl_g2_emit_pass()`, and independently re-validated by `nvmtl_g2_runtime_validate_ib_invariants()` (which adds `nvmtl_g2_validate_ib()`, `nvmtl_g1_runtime_check_release_mem_split()`, VS/PS metadata validation, a full expected pass/draw register table walk, and DB/MRT checks) before any submission:

| # | Invariant | Validator / Enforcement |
| --- | --- | --- |
| 1 | **NGG-VS `s[0:1]` ring_offsets prefix** | `nvmtl_g1_runtime_validate_vs()` requires the first VS ISA dword to equal `NVMTL_G1_NGG_VS_SGPR_PREFIX_DW0` (`0xBE8E010C`) so `USER_DATA_GS_0` lands at `s8`, and the last dword to be `s_endpgm` (`0xBFB00000`). |
| 2 | **PS `alpha_func = ALWAYS`** | `nvmtl_g1_runtime_validate_ps()` requires `DB_SHADER_CONTROL.Z_ORDER == EARLY_Z_THEN_LATE_Z` (`0x10`), `KILL_ENABLE` set iff `has_discard`, and rejects the unconditional discard dword `0x917E7E7E`; `SPI_SHADER_Z_FORMAT` matches depth export. |
| 3 | **`GE_PC_ALLOC` derived dynamically from VS `rsrc4`** | `nvmtl_g1_runtime_expected_ge_pc_alloc()` returns `0` when `RSRC4.LATE_ALLOC_GS == 0`, else `OVERSUB_EN(1) | NUM_PC_LINES(255)` (`0x1FF`); the IB walker checks every emitted `GE_PC_ALLOC` write against the compiled VS metadata. |
| 4 | **Split PWS flush vs 64-bit EOP fence `RELEASE_MEM`** | `nvmtl_g1_runtime_check_release_mem_split()` walks PM4 packets: every PWS-enabled `RELEASE_MEM` must have `w2..w7 == 0`; any non-PWS 64-bit fence `RELEASE_MEM` (`DATA_SEL=64BIT`) must be a separate packet preceded by a PWS `RELEASE_MEM` (`PWS_ENABLE=1`) + PWS `ACQUIRE_MEM`. |
| 5 | **`SPI_PS_INPUT_ENA/ADDR` Mesa invariant + `SPI_BARYC_CNTL`** | `nvmtl_g1_runtime_spi_ps_input_valid()` requires non-zero PERSP/LINEAR/STIPPLE selection and rejects `POS_W` without PERSP; the G2 compiler hook and validator require `SPI_BARYC_CNTL == 0x00020000`; the IB walker checks every emitted `SPI_PS_INPUT_ENA/ADDR` write. |
| 6 | **GFX11 DB `SW_MODE=24` (`ADDR_SW_64KB_Z_X`) + 64 KiB-aligned DB VAs** | Runtime rejects linear `SW_MODE=0`, combined interleaved D32F_S8, and unaligned/<64 KiB Z/S VAs with `DEPTH_UNALIGNED_OR_LINEAR`; the validator checks the emitted `DB_Z_INFO`/`DB_STENCIL_INFO` (`SW_MODE=24`, `ITERATE_256=1`), `DB_Z/STENCIL_READ/WRITE_BASE[_HI]`, `DB_DEPTH_SIZE_XY`, `DB_DEPTH_CLEAR`, `DB_DEPTH_VIEW`, `DB_DEPTH_CONTROL`, `DB_STENCIL_CONTROL`, `DB_STENCILREFMASK[_BF]`. |
| 7 | **MRT0/MRT1 parity with clean single-RT behavior** | Single-RT PS `SPI_SHADER_COL_FORMAT`/`CB_SHADER_MASK` must be a non-zero low nibble only; 2-RT PS requires `SPI_SHADER_COL_FORMAT = 0x44` and `CB_SHADER_MASK = 0xFF`; `CB_TARGET_MASK` packs each RT's 4-bit write mask; `CB_COLOR2/3_INFO = 0`, `CB_COLOR1` base/info/attrib registers match the second attachment. |

The runtime appends the two verified tail NOPs (`0xFFFF1000`) required by the async raw-IB submitter only after re-validation passes, and collects VMID A poison ranges for every captured render target, depth/stencil surface, VBO, FBO, and IBO.

---

## 5. Structured Telemetry

`nvmtl_g2_runtime_stats` is lock-free/atomic and reset on explicit gate configuration when requested. `nvmtl_g2_runtime_format_stats()` emits:

```text
g2_attempts=<n> g2_submits=<n> g2_fallbacks=<n> g2_draws=<n> g2_indexed_draws=<n>
g2_depth_stencil_draws=<n> g2_mrt_draws=<n> g2_compile_attempts=<n> g2_compile_rejects=<n>
g2_fallback_gate_off=<n> g2_fallback_depth_unaligned_or_linear=<n> g2_fallback_unsupported_mrt=<n>
g2_fallback_unsupported_format=<n> g2_fallback_unsupported_state=<n>
g2_fallback_shader_compile_reject=<n> g2_fallback_invariant_reject=<n>
g2_fallback_null_or_malformed=<n> g2_fallback_io_or_submit=<n>
```

- `g2_attempts/g2_submits/g2_fallbacks` count complete G2 pass encode/submit attempts (one submit per native `IP_GFX` submission, one fallback per refused pass, including pre-encode refusals and gate-off attempts).
- `g2_draws/g2_indexed_draws/g2_depth_stencil_draws/g2_mrt_draws` count draws emitted on the native G2 path (the latter three count draws in indexed passes, passes with depth/stencil attachments, and 2-RT passes respectively).
- `g2_compile_attempts/g2_compile_rejects` count Graphics ABI v2 VS/PS compile attempts and refusals for G2 shaders.
- `g2_fallback_*` index the nine `nvmtl_g2_fallback_bit` reasons (`0 = gate_off`, `1 = depth_unaligned_or_linear`, `2 = unsupported_mrt`, `3 = unsupported_format`, `4 = unsupported_state`, `5 = shader_compile_reject`, `6 = invariant_reject`, `7 = null_or_malformed`, `8 = io_or_submit`).

---

## 6. MIT Metal API 3D Probe (`tools/metal_native_render_g2_probe.m`)

The probe compiles one MSL library with `g2_vbo_vs` (reads `device const G2Vertex *verts [[buffer(0)]]` by `vertex_id`), `g2_solid_fs`, and `g2_mrt_fs` (writes `[[color(0)]]` and `[[color(1)]]`), and runs five offscreen 64x64 scenes:

| Scene | Shaders / state | Target / depth | Expected result |
| --- | --- | --- | --- |
| `vbo_triangle` | `g2_vbo_vs` + `g2_solid_fs`; non-indexed 3-vertex VBO (`setVertexBuffer:...attributeStride:sizeof(G2Vertex) atIndex:0`), `drawPrimitives:` | Buffer-backed `RGBA8Unorm`, `DontCare` + `Store` | Exact constant color fill (native G2 eligible) |
| `indexed_quad_u16` / `indexed_quad_u32` | `g2_vbo_vs` + `g2_solid_fs`; 4-vertex VBO + 6-index IBO with both `MTLIndexTypeUInt16` and `MTLIndexTypeUInt32`, `drawIndexedPrimitives:` | Buffer-backed `RGBA8Unorm`, `DontCare` + `Store` | Exact constant color fill (native G2 eligible) |
| `depth_d32f_overlap` | `g2_vbo_vs` + `g2_solid_fs`; near/far/mid overlapping quads with `MTLDepthStencilState` (`Less`, `depthWriteEnabled = YES`), clear depth 1.0 | Buffer-backed `RGBA8Unorm` + `MTLPixelFormatDepth32Float` | Near occludes far + clear depth behavior verified pixel-exact |
| `stencil_mrt` | `g2_vbo_vs` + `g2_mrt_fs`; background quad, stencil mask write (`Replace`, ref 1) and masked draw (`Equal`, ref 1) via `setStencilFrontReferenceValue:backReferenceValue:`; two color attachments `colorAttachments[0]` + `[1]` | 2x `RGBA8Unorm` + combined `MTLPixelFormatDepth32Float_Stencil8` (clear depth/stencil) | Left masked region / right background verified pixel-exact on both RTs (combined D32F_S8 + clears fail closed to RADV) |
| `failclosed_d16_depth` | `g2_vbo_vs` + `g2_solid_fs`; `MTLDepthStencilState` always/no-write; unsupported `MTLPixelFormatDepth16Unorm` depth attachment | Buffer-backed `BGRA8Unorm` + `Depth16Unorm` | Exact BGRA fill; must fail closed to RADV without crash |

CLI contract:

```sh
# Offline modes — never calls MTLCreateSystemDefaultDevice() or any GPU submission path
./metal_native_render_g2_probe --help
./metal_native_render_g2_probe --dry-run
./metal_native_render_g2_probe --self-test
./metal_native_render_g2_probe --validate-source

# Refused without the explicit acknowledgement (exit 3, gpu_calls=0)
./metal_native_render_g2_probe --live

# Gated live run (owner-approved hardware only; NEVER run during offline tasks / CI)
# --timeout-ms bounds each command-buffer completion wait (1..10000, default 2000);
# a timeout fails closed with exit 5 and skips remaining scenes/readbacks.
NVMTL_RENDER_BACKEND=native \
NVMTL_RENDER_ALLOW_PROC=metal_native_render_g2_probe \
NVMTL_RENDER_G2=1 \
NVMTL_AIR_GRAPHICS_COMPILER=nir \
./metal_native_render_g2_probe --live --i-understand-live-gpu --timeout-ms 2000
```

Run the same probe without any `NVMTL_RENDER_*` variables for the RADV control comparison. Under the opt-in set, `vbo_triangle` and `indexed_quad_u16/u32` are expected to hit the native G2 path, while `depth_d32f_overlap`, `stencil_mrt` (combined D32F_S8 + clear load actions), and `failclosed_d16_depth` (unsupported depth format) fail closed to RADV and still verify pixel-exact. `--dry-run` prints `MODE=dry-run gpu_calls=0 state=skipped`, the active `NVMTL_RENDER_BACKEND`, `NVMTL_RENDER_ALLOW_PROC`, `NVMTL_NO_NATIVE_RENDER`, `NVMTL_RENDER_G2`, `NVMTL_RENDER_G2_ENABLE`, `NVMTL_AIR_GRAPHICS_COMPILER`, `render_mode=control|optin`, and the per-scene plan lines.

Exit codes: `0` pass/help/dry-run/self-test/validate-source, `1` pixel mismatch, `2` usage error, `3` `--live` refused without `--i-understand-live-gpu`, `4` Metal setup/runtime failure, `5` `--live` command-buffer completion timeout (fail-closed termination; see `docs/item297-g2-probe-timeout.md`).

---

## 7. Offline Build & Verification (0 GPU Submissions)

All commands below are strictly offline (`nice -n 15`, `-j2` for Make targets):

```sh
# 1. Pure-C11 G2 runtime compile + ASan+UBSan unit suite (0 GPU submissions)
nice -n 15 make -j2 check-native-render-g2-runtime-compile test-native-render-g2-runtime

# 2. G1 runtime, G2 core emitter/validator/probe, and G2 probe offline Python tests
nice -n 15 make -j2 test-native-render-g1-runtime test-native-render-g2 test-native-render-g2-probe
nice -n 15 make -j2 test-metal-native-render-g2-probe
python3 -B tests/test_metal_native_render_g2_probe.py

# 3. Syntax-only driver checks + full driver bundle build (verify 0 new warnings, then remove artifacts)
nice -n 15 make -j2 check-nmplugin-compile
nice -n 15 sh src/nmplugin/build.sh > /tmp/nvmtl_build.log 2>&1
rm -rf src/nmplugin/NVMTLDriver.new src/nmplugin/build /tmp/nvmtl_build.log

# 4. Privacy audit (must report 0 violations)
python3 .github/scripts/privacy_audit.py --diff origin/main
```

Note: the repository privacy audit script lives at `.github/scripts/privacy_audit.py`; there is no `tools/privacy_audit.py`.

Verified offline results for this change (no live Metal/Vulkan device was opened and no live GPU workload was dispatched):

- `check-native-render-g2-runtime-compile`: **OK** (2 pure-C11 TUs, `-Wall -Wextra -Werror`, 0 warnings).
- `test-native-render-g2-runtime`: **PASS — 547 passed, 0 failed** (gate contract, telemetry, compiler hook, indexed/non-indexed multi-draw, dynamic `GE_PC_ALLOC`, split PWS/EOP fence, color formats/blends/write masks, depth/stencil + DB `SW_MODE=24`, MRT0/MRT1, cull/winding/viewport/scissor, fail-closed matrix, and negative IB/register/shader-metadata invariant mutations; ASan+UBSan clean).
- `test-native-render-g1-runtime`: **PASS — 301 passed, 0 failed**.
- `test-native-render-g2`: **PASS — 138 passed, 0 failed**.
- `test-native-render-g2-probe`: **PASS — 234 passed, 0 failed**, plus `native_render_g2_probe --dry-run --suite --verbose` **DRY-RUN PASS (4/4 scenes, 0 IOKit calls, 0 GPU submissions)** (the probe binary's `--live` refusal gate exits 3 without opening Metal).
- `tests/test_metal_native_render_g2_probe.py`: **Ran 5 tests — OK** (source contract/license, zero-warning `xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation` compile, Metal/Foundation-only linkage, offline `--dry-run`/`--self-test` 32/32/`--validate-source` `shaders=3 tokens=14` under control/opt-in/alias/kill-switch/G1-only envs, `--live` refusal exit 3, usage errors exit 2; never runs `--live --i-understand-live-gpu`).
- `check-nmplugin-compile`: **OK** (syntax-only, no bundle written).
- `src/nmplugin/build.sh`: **OK** (`built NVMTLDriver.new`; 0 new warnings in the new `nvmtl_native_render_g2.c` / `nvmtl_native_render_g2_runtime.c` TUs or modified `NVMTLObjects.m`/`nvmtl_vk.c` hunks; pre-existing warnings unchanged; generated `NVMTLDriver.new` and `build/` artifacts removed afterward).
- Privacy audit (`.github/scripts/privacy_audit.py --diff origin/main`, after staging all 12 changed files): **OK — 12 file(s) scanned, 0 violations**.

---

## 8. Safety & Rollback

- The probe and all unit tests are standalone offline binaries; none of the offline commands opens a Metal device, submits a GPU command, or touches `/System`, `/Library`, `/Users/Shared`, `NVMTLDriver.bundle`, `NMTrustList.kext`, `nvrm610.conf`, EFI, AuxKC, or NVRAM.
- `--live --i-understand-live-gpu` is strictly owner-approved hardware acceptance work and must never be run by automated offline CI or offline tasks. On any live failure, stop immediately, keep the driver bundle untouched, and fall back to RADV by unsetting `NVMTL_RENDER_G2` (G1-only), unsetting `NVMTL_RENDER_BACKEND` (full RADV), or setting `NVMTL_NO_NATIVE_RENDER=1` (global kill switch).
- Build identity invariants are unchanged: `kKextBuild` remains `36`; legacy `src/phxbringup/PhxBringup.cpp` is untouched; `LICENSE`, `LICENSES/`, and `THIRD_PARTY_NOTICES.md` are untouched.

---

## 9. Wave 16 W16-NM3 Additions (Item 266) — Opt-In Interaction, Telemetry, Coherency

Full design and verification notes live in `docs/wave16-nm3-realapp-optin-telemetry.md`.

### 9.1 Exact opt-in environment interaction

Per-app opt-in (`NVMTL_NATIVE_APP_ALLOWLIST=<exact progname>` or `app-profiles.conf` `native_optin=1`)
fills **only knobs the operator has not set** (`setenv(..., overwrite=0)`):

| Knob | Default filled by opt-in | Notes |
| --- | --- | --- |
| `NVMTL_BACKEND` | `native` | Unified native bus |
| `NVMTL_COMPUTE_BACKEND` | `native` | Native compute (P3) |
| `NVMTL_COMPUTE_P3` | `1` | Bounded Private buffer VMID-B backing |
| `NVMTL_COMPUTE_WAVE_SIZE` | `32` | **Wave32 interlock — never override** |
| `NVMTL_BLIT_BACKEND` | `native` | MEC CP-DMA blit |
| `NVMTL_RENDER_BACKEND` | `native` | G1/G2 render gate (strict `native` spelling) |
| `NVMTL_RENDER_ALLOW_PROC` | exact `getprogname()` | Never a wildcard/blanket token |
| `NVMTL_RENDER_G2` | `1` | G2 3D backend |
| `NVMTL_RENDER_G2_AIR_NIR` | `1` | G2 AIR -> NIR bridge selection |
| `NVMTL_AIR_COMPILER` | `nir` | Compute AIR -> NIR selection |
| `NVMTL_AIR_GRAPHICS_COMPILER` | `nir` | Graphics ABI v2 selection |
| `NVMTL_RENDER_PRESENT` | `1` | Native present epilogue (window-attached drawables only) |
| `NVMTL_NATIVE_BUS_TAKEOVER` / `NVMTL_NATIVE_BUS_PRESENT` | `1` | Unified bus takeover/present |
| `NVMTL_AIR_COMPILER_FC`, `NVMTL_AIR_COMPILER_TEX`, `NVMTL_COMPUTE_P2` | **not set by opt-in** | Stay operator-set until W16-NM1/NM2 FC/TEX/P2 checks are green. `NVMTL_AIR_COMPILER_FC=1` is required for the FC forwarding wrapper / `nvmtl_g2_pipeline_fc_specs()` hand-off. |

Guard precedence (unchanged by Wave 16):

1. `NVMTL_NO_NATIVE_OPTIN=1` (exact `"1"`) kills opt-in unconditionally.
2. Critical processes (`WindowServer`, `loginwindow`, `CoreDisplay`, `Dock`, `WindowManager`,
   `SystemUIServer`) are never auto-opted; only `NVMTL_NATIVE_OPTIN_ALLOW_CRITICAL=1` (exact `"1"`)
   with an explicit exact-name match overrides the guard for documented debugging.
3. `NVMTL_NO_NATIVE_RENDER=1` / `NVMTL_NO_NATIVE_COMPUTE=1` suppress the whole opt-in application.
4. An explicit operator environment or `nvrm610.conf` knob always wins over opt-in defaults.
5. Auto-demotion: `>=2` native transport failures within 30 s (or kernel fail-closed) latches
   `native_fallback_forced`; every later command buffer stays on RADV, and telemetry reports
   `native_fallback_forced=1` + `native_transport_failures=<n>`.

### 9.2 Telemetry additions

`NVMTL_TELEMETRY_SUMMARY=1|json` now also emits (when non-zero, appended after the unchanged Wave 14
keys): `app`, `g2_attempts`, `g2_submits`, `g2_pass_attempts`, `g2_passes_native`, `g2_cb_total`,
`g2_cb_native`, `g2_compile_rejects`, hit-rate ppm values, the 13 `g2_fallback_*` refusal buckets,
`g2_cb_mixed_encoder_fallbacks`, `g2_cb_uncommitted_enqueue_fallbacks`,
`g2_cb_event_overflow_fallbacks`, `g2_coh_radv_boundaries`, `g2_coh_desync_rejects`,
`multipass_*`, `blit_*`, `air_nir_graphics_unsupported_fallbacks`,
`air_nir_graphics_compile_failures`, `native_fallback_forced`, `native_transport_failures`.

Commit-time refusal telemetry now propagates the exact capture mask
(`nvmtl_g2_runtime_capture_ineligible_mask()` / `nvmtl_mp_cb_capture_g2_ineligible_mask()`); the
former generic `0x10` collapse at the event-overflow, mixed-encoder and multipass sites is gone.

### 9.3 Backing, capture guards & coherency

- Plain non-multisample color textures call `nvmtl_g2_runtime_plan_surface_backing()` and receive a
  VMID-B `_g2NativeBuf` once the planner (I-2, W16-NM2) returns `is_depth=0` eligible; on
  `origin/main` the planner still returns ineligible, so the change is inert and fail-closed.
- `_g2NativeBuf` color attachments and sampled textures are accepted when `pitch*height` fits the
  allocated plane; `nvmtl_g1_shadow_fill_surface()` emits a `LINEAR_BUFFER` descriptor for them.
- Fail-closed capture guards: attachment `level`/`slice`/`depthPlane != 0` (`UNSUPPORTED_STATE`), and
  sampled textures with mip count > 1, array length > 1, sample count > 1, or non-2D type
  (`UNSUPPORTED_TEXTURE` / G1 `UNSUPPORTED_LAYOUT`).
- `_g2NativeBuf` (depth/stencil **and** color/sampled) is tracked at RADV boundaries in
  `NVMTLEventSync.m` + `nvmtl_vk.c`. A dirty B<->A transfer without a RADV alias latches sticky
  `desync`; native G1/G2/multipass commits refuse fail-closed and count `g2_coh_desync_rejects`.
  Linear color/sampled B<->A transfer via the RADV image<->buffer path is deferred to Wave 17.

### 9.4 Probes

- `tools/metal_native_realapp_e2e_probe.m --windowed / --plain-rt`: windowed `CAMetalLayer`
  (runtime class lookup, no QuartzCore link dependency) + sRGB `BGRA8Unorm_sRGB` drawable + plain
  `MTLStorageModePrivate` RT + private `Depth32Float` depth. Offline `--self-test`,
  `--validate-source`, `--dry-run` stay `gpu_calls=0`.
- `tools/metal_realapp_mtkview_probe.m`: minimal MTKView app (private depth + sRGB drawable + 3
  pipelines / 6 draws per frame).
- `tools/metal_realapp_scenekit_probe.m`: SceneKit offscreen harness documenting 4x MSAA fail-closed
  (`0x400` / resolve `0x800`; deferred to Wave 17). Item 291 adds live-only `--snapshot-out PATH`
  frame-0 1x PNG export for CPU-only RADV-control comparison with `tools/pixel_diff.py`
  (`docs/item291-scenekit-pixel-diff.md`).
