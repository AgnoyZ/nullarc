# Native Render G1a — Standalone Offscreen G1 Compositor PM4 Executor & Shadow Profiler (Item 148)

**Status:** Pure-C11 standalone offscreen PM4 executor, built-in GFX11 `IP_GFX` IB validator, Stage 3 Phase 9 VS/PS metadata binder, shadow dry-run profiler, and ASan+UBSan unit test suite complete (**100% offline**: zero live system mutations, zero GPU submissions, zero `NVMTLObjects.m` / `Makefile` / kext modifications).

Builds directly on:
- `src/nmplugin/nvmtl_native_render_g1_plan.{h,c}` & `docs/NATIVE-RENDER-G1-WINDOWSERVER-PLAN.md` (PR #80 — G1 eligibility classifier, fail-closed env gate, barrier & batch planner),
- `src/nmplugin/nvmtl_pm4_gfx11_tex.{h,c}` (P2 GFX11 `T#`/`S#` and Set-0 mixed descriptor-table builders),
- `src/nmplugin/nvmtl_pm4_gfx11_render.{h,c}` (G0 GFX11 `IP_GFX` PM4 preamble, CB0, NGG-VS, PS, and base CP packet walker),
- `docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md` & `tools/stage3_air_nir_poc/air_nir_abi.h` (PR #97 — Stage 3 Phase 9 GFX11 Wave32 VS/PS compiler metadata contract),
- Mesa RADV GFX11 `ac_cmdbuf_cp.c:295-310` & `ac_formats.c:860-935` (verified `SPI_ATTRIBUTE_RING_BASE` `VA[47:16]` encoding and CB0/SX downconvert rules).

---

## 1. File Ownership & Deliverables

All files are strictly new standalone modules with zero conflicts against parallel workstreams:

| File | Role |
| --- | --- |
| `src/nmplugin/nvmtl_native_render_g1_exec.h` | Pure-C11 G1a/G1b PM4 executor API, Stage 3 Phase 9 VS/PS shader binding structs (including split `vs_ubo_va`/`ps_ubo_va` BDAs and GFX11 graphics scratch ring `SPI_TMPRING_SIZE`/`SPI_GFX_SCRATCH_BASE_LO/HI`), built-in IB validator diagnostics, and read-only shadow profiler (`nvmtl_g1_shadow_profile_t`). |
| `src/nmplugin/nvmtl_native_render_g1_exec.c` | Fail-closed pre-flight gate integration, full GFX11 `IP_GFX` multi-layer compositor PM4 emission with PR #113 VRS 1x1 + 1x sample-loc cold-state reset, `SPI_ATTRIBUTE_RING` `VA[47:16]` encoder, explicit `SPI_TMPRING_SIZE` + `SPI_GFX_SCRATCH_BASE_LO/HI` emission, P2 `T#`/`S#` bridge, inter-draw hazard barrier emission, built-in CP validator, and shadow profiler. |
| `tests/test_native_render_g1_exec.c` | Comprehensive offline ASan+UBSan test suite (**210 assertions**) covering VRS 1x1 reset, split VS/PS UBO BDAs, `SPI_TMPRING_SIZE` / `SCRATCH_EN` consistency, and a 4-frame simulated WindowServer shadow replay. |
| `docs/NATIVE-RENDER-G1A-EXECUTOR.md` | Architecture, PM4 packet layout, Stage 3 Phase 9 VS/PS contract, standalone compile/test command, and WindowServer rollout gate. |

---

## 2. Architecture & Fail-Closed Execution Contract

`nvmtl_g1_exec_encode_pass()` enforces a strict multi-stage fail-closed pipeline before writing a single dword into the caller's IB:

1. **Hard Pre-Flight Eligibility Gate (`nvmtl_g1_classify_pass()`):**
   - Runs first on `(gate, pass)` before touching the IB.
   - If `verdict.eligible == 0`, `verdict.execute_native == 0` (including `radv` and read-only `shadow` modes), or `verdict.fallback_mask != 0`, returns `NVMTL_G1_EXEC_ERR_FALLBACK` immediately with the exact `NVMTL_G1_FB_*` bitmask and **0 dwords written**.
2. **Coherency Barrier & Batch Planning (`nvmtl_g1_plan_barriers()`, `nvmtl_g1_plan_batch()`):**
   - Computes pre-pass, inter-draw read-after-write (`CB_GL2_RAW`), constant-blend (`PS_PARTIAL_FLUSH`), post-pass, and `PhxAccel` display present fence barriers. Refuses cleanly on overflow (`NVMTL_G1_EXEC_ERR_BARRIER_PLAN`).
3. **Hardware Resource Pre-Validation:**
   - Verifies mandatory GFX11 VMID B `SPI_ATTRIBUTE_RING` backing (`hi32 == 0xFFFF8000`, 64 KiB aligned, size in `[64 KiB..16 MiB]`, including `va_high_first = 0xFFFF800000000000`), optional 8B-aligned 64-bit fence VA, and Wave32 (`wave_size == 32`) metadata for every VS/PS shader referenced by the pass.
4. **Atomic PM4 Emission & Built-In Self-Validation:**
   - Snapshots `ib->ndw` on entry; any overflow or error rolls `ib->ndw` back atomically without clobbering prior dwords or overflowing `cap_dw`.
   - Runs `nvmtl_g1_exec_validate_ib()` on the emitted slice before returning `NVMTL_G1_EXEC_OK`.

---

## 3. GFX11 (`gfx1103` Phoenix) PM4 Packet Layout

| Stage | Packets & Registers | Hardware Invariant / Source |
| --- | --- | --- |
| **1. Preamble** | `PKT3_CONTEXT_CONTROL`, SH/Context/UCONFIG GFX11 defaults, PR #113 cold-state VRS/1x sample-loc reset (`PA_SC_VRS_OVERRIDE_CNTL=0`, `GE_VRS_RATE=0`, `PA_SU_PRIM_FILTER_CNTL=0xC0000000`, `PA_SC_CENTROID_PRIORITY_0/1=0`, `PA_SC_AA_SAMPLE_LOCS_PIXEL_*_0=0`), `PIXEL_PIPE_STAT_CONTROL` (Phoenix 4 RB mask `0xF`) | No `PKT3_CLEAR_STATE` on GFX11 (`ac_gpu_info.c:1126`); prevents inheriting RADV's `0x51` 2×2 flat-shading VRS override across the shared GFX11 ring; depth/stencil disabled (`DB_Z_INFO=0`, `DB_STENCIL_INFO=0`). |
| **2. Pre-Pass Cache Invalidate** | `PKT3_ACQUIRE_MEM` (`CP_ME`, `GCR_CNTL = GLI_ALL \| GLM_WB/INV \| GLK_INV \| GLV_INV \| GL1_INV \| GL2_INV/WB \| SEQ_FWD`) | Ensures texture L0/L1/GL2 and shader I$/K$ see fresh IOSurface pixels. |
| **3. Mandatory `SPI_ATTRIBUTE_RING` & `SPI_TMPRING_SIZE`** | PWS idle wait (`RELEASE_MEM(BOTTOM_OF_PIPE_TS)` + `ACQUIRE_MEM(CP_ME)`) + `SET_UCONFIG_REG(R_031110, 4)` + `SET_CONTEXT_REG(R_0286E8, 3)` (`SPI_TMPRING_SIZE`, `SPI_GFX_SCRATCH_BASE_LO/HI`) | Verified against Mesa `ac_cmdbuf_cp.c:303-309, 382-397`: `R_031118=(uint32_t)(va >> 16)` (exact `VA[47:16]`, so `0xFFFF800000000000` -> `0x80000000`), `R_03111C=0x0002000B` (`768 KiB`, `L1_POLICY=1`). Always emits `R_0286E8..F0` (either configured for `RSRC2.SCRATCH_EN=1` shaders via `WAVES \| WAVESIZE(bytes_per_wave >> 8)` + 256B-aligned `scratch_va`, or explicitly `0` when all shaders have `SCRATCH_EN=0` to wipe stale RADV scratch state). |
| **4. Color Target 0 (`CB_COLOR0_*`)** | `CB_COLOR0_VIEW/INFO/ATTRIB/FDCC`, `BASE/BASE_EXT`, `DCC_BASE=0`, `ATTRIB2/3`, `CB_TARGET_MASK`, `CB_SHADER_MASK`, `CB_COLOR_CONTROL`, `SX_PS_DOWNCONVERT/EPSILON` | Supports `SW_LINEAR` 256B-pitched `BGRA8Unorm` (`COLOR_8_8_8_8`, `SWAP_ALT`, `NUMBER_UNORM`), `BGRA8Unorm_sRGB` (`NUMBER_SRGB`, `epsilon=0`), `RGBA8Unorm` (`SWAP_STD`), `RGBA8Unorm_sRGB`, `BGR10A2Unorm` (`COLOR_2_10_10_10`, `SX_RT_EXPORT_2_10_10_10`), and `RGBA16Float` (`COLOR_16_16_16_16`, `NUMBER_FLOAT`, `SX_NO_CONV`). |
| **5. Optional `LOAD_CLEAR` Quad** | Opaque full-RT 6-vertex quad using `quad_vs` + `solid_ps` with `clear_color[0..3]` | Emitted automatically whenever `color[0].load_action == NVMTL_G1_LOAD_CLEAR` (including clear-only 0-draw passes). |
| **6. Multi-Layer Draw Loop** | Per-draw hazard barriers (`INTER_DRAW_CB_GL2_RAW` or `PS_PARTIAL_FLUSH`), `PA_CL_VPORT_*`, `PA_SC_{WINDOW,GENERIC,VPORT_0}_SCISSOR_TL/BR`, `CB_BLEND0_CONTROL` + `SX_MRT0_BLEND_OPT` (+ `CB_BLEND_RED..ALPHA`), NGG-VS (`R_00B320` ES PGM + `R_00B228..R_00B204` GS RSRC + `VGT_SHADER_STAGES_EN.GS_W32_EN=1`), PS (`R_00B020..R_00B004` + `SPI_PS_INPUT_*` + `SPI_PS_IN_CONTROL.PS_W32_EN=1` + `DB_SHADER_CONTROL`), `USER_DATA_{GS,PS}_0..`, `VGT_PRIMITIVE_TYPE`, `NUM_INSTANCES`, `PKT3_DRAW_INDEX_AUTO` | Supports solid fill, 2D linear textured quad (via P2 `T#`/`S#` either in Set-0 table or inline G0.5 SGPRs), rounded-rect SDF clip mask (`DB_SHADER_CONTROL.KILL_ENABLE`), and custom Stage 3 `AIR_NIR_GFX` shaders. |
| **7. Post-Pass Teardown & Display Fence** | `EVENT_WRITE(VGT_FLUSH=36)` + `EVENT_WRITE(FLUSH_AND_INV_CB_META=46)` + `PKT3_RELEASE_MEM` (`FLUSH_AND_INV_CB_DATA_TS \| GLM_WB/INV \| GLV/GL1_INV \| GL2_WB/INV \| SEQ_FWD \| PWS_ENABLE` + optional 64-bit `DATA_SEL=2` fence write to `fence_va`) + PWS `PKT3_ACQUIRE_MEM(CP_ME)` | Guarantees coherent `SW_LINEAR` pixels in memory and optional 64-bit sequence retirement for `PhxAccel` zero-copy display handoff. |

---

## 4. Stage 3 Phase 9 VS/PS Integration Contract

`nvmtl_g1_exec_vs_shader` and `nvmtl_g1_exec_ps_shader` map 1:1 to the GFX11 register metadata exported by `tools/stage3_air_nir_poc/air_nir_abi.h` (PR #97):

- **NGG-VS fields:** `isa_va`, `wave_size == 32`, `rsrc1..4`, `spi_vs_out_config`, `spi_shader_pos_format`, `pa_cl_vs_out_cntl`, `vs_param_exports`, `vs_has_attr_ring`, `user_sgpr_count`, `scratch_bytes_per_wave`.
- **PS fields:** `isa_va`, `wave_size == 32`, `rsrc1..4`, `spi_ps_input_ena`, `spi_ps_input_addr`, `spi_ps_in_control`, `spi_shader_col_format`, `cb_shader_mask`, `spi_baryc_cntl`, `db_shader_control`, `n_ps_input_cntl`, `ps_input_cntl[0..15]`, `has_discard`, `has_textures`, `user_sgpr_count`, `scratch_bytes_per_wave`.
- **Split VS/PS UBO BDA contract:** `nvmtl_g1_exec_draw_aux` provides dedicated `vs_ubo_va` (`USER_DATA_GS[0..1]`) and `ps_ubo_va` (`USER_DATA_PS[0..1]`) slots (each falling back to `uniform_buf_va` when 0) so NGG-VS quad-rect uniforms and PS color/tint/SDF uniforms never collide at offset `+0`.
- Convenience initializers (`nvmtl_g1_exec_init_phase9_{quad_vs,solid_ps,textured_ps,rounded_rect_ps}`) are pinned to the exact dual-tree Mesa ACO register values from `docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md` §3 (including `scratch_bytes_per_wave = 2304` on `quad_vs` and `1024` on `textured_ps`).

---

## 5. Built-In IB Validator & Shadow Dry-Run Profiler

### 5.1 Built-In Validator (`nvmtl_g1_exec_validate_ib()`)
Runs the base GFX11 CP packet walker (`nvmtl_pm4_gfx11_render_validate_ib()`) and additionally enforces:
- Packet framing, alignment, no MEC/compute opcodes, no legacy HW VS (`0xB100..0xB1FF`) registers, no `PKT3_CLEAR_STATE`.
- Pre-draw GFX11 VRS 1x1 reset (`PA_SC_VRS_OVERRIDE_CNTL == 0`, `GE_VRS_RATE == 0`) so RADV's `0x51` flat-shading VRS state can never leak across the shared GFX11 ring.
- Pre-draw `SPI_TMPRING_SIZE (0x286E8)` and `SPI_GFX_SCRATCH_BASE_LO/HI (0x286EC/F0)` consistency with `RSRC2_{GS,PS}.SCRATCH_EN`.
- Pre-pass `ACQUIRE_MEM` texture/L1/L2 invalidation prior to the first draw.
- Non-zero `SPI_ATTRIBUTE_RING_BASE (0x31118)` with exact high-window `VA[47:32] == 0x8000` bits and valid `SPI_ATTRIBUTE_RING_SIZE (0x3111C)` emitted before the first draw.
- Valid non-zero 256B-aligned VS (`ES_LO/HI`) and PS (`PS_LO/HI`) shader VAs and active Wave32 flags (`GS_W32_EN=1`, `PS_W32_EN=1`).
- Post-pass `VGT_FLUSH` + `RELEASE_MEM` (`FLUSH_AND_INV_CB_DATA_TS | GL2_WB | GL2_INV`) + PWS `ACQUIRE_MEM`, plus 8B-aligned 64-bit fence VA check when `require_fence != 0`.

### 5.2 Shadow Dry-Run Profiler (`nvmtl_g1_shadow_profile_t`)
Designed to drop cleanly into `NVMTLObjects.m` in a future read-only profiling PR without changing a single rendered pixel:
- `nvmtl_g1_shadow_profile_begin_frame()` / `record_pass()` / `end_frame()` classify every render pass in `NVMTL_RENDER_BACKEND=shadow` mode, tracking per-frame full/partial/fallback counts, G1a/G1b tier breakdown, cumulative & peak estimated PM4 dword and Set-0 byte budgets, and sorted top fallback blockers (`nvmtl_g1_shadow_profile_top_reasons()` + `nvmtl_g1_shadow_profile_format_summary()`).

---

## 6. Standalone Offline Compile & ASan+UBSan Verification

Because this PR intentionally avoids modifying `Makefile` to keep zero conflicts across parallel PRs, run the exact standalone compile & test command directly:

```sh
nice -n 15 clang -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
    -fno-sanitize-recover=all -Isrc/nmplugin \
    tests/test_native_render_g1_exec.c \
    src/nmplugin/nvmtl_native_render_g1_exec.c \
    src/nmplugin/nvmtl_native_render_g1_plan.c \
    src/nmplugin/nvmtl_pm4_gfx11_render.c \
    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
    src/nmplugin/nvmtl_pm4_compute.c \
    -lm -o /tmp/test_native_render_g1_exec && \
ASAN_OPTIONS=detect_leaks=0 /tmp/test_native_render_g1_exec && \
rm -f /tmp/test_native_render_g1_exec
```

Verified output (**0 warnings, 0 ASan/UBSan errors, 0 GPU submissions**):

```text
  G1 Shadow Profile: frames=4 (full=1 partial=2 fallback=1) passes=3/8 (37.5%, g1a=3 g1b=0) draws=28/29 (96.6%) est_ib_dw=1944 (max_frame=648 max_pass=648) top_fallback=[depth_stencil:2,tiled_surface:2,msaa:1,unsupported_shader:1]
test_native_render_g1_exec: 210 passed, 0 failed
```

---

## 7. WindowServer Rollout Gate (Unchanged Fail-Closed Safety Contract)

1. **No live execution in this PR:** all verification is 100% offline CPU/PM4/ASan+UBSan only.
2. **Next PR (Phase 1 — Read-Only Shadow Hook):** wire `nvmtl_g1_shadow_profile_t` into `NVMTLObjects.m` behind `NVMTL_RENDER_BACKEND=shadow` + exact `NVMTL_RENDER_ALLOW_PROC=WindowServer` to collect real live desktop eligibility % and top fallback histograms (0 native GPU submissions).
3. **Phase 2 — Offscreen Metal Test App:** validate `nvmtl_g1_exec_encode_pass()` on real `gfx1103` hardware only under explicit owner approval with pixel-exact readback against RADV, `kKextBuild == 36`, Wave32 interlock intact, and 0 fault/hang/reset increments.
4. **Phase 3 — Opt-In WindowServer G1a:** require selector-23 exact-receipt `ARM`/`COMPOSITE` binding (`surfshare_bound == 1`) and instant `NVMTL_NO_NATIVE_RENDER=1` kill switch before enabling native compositing on `WindowServer`.
