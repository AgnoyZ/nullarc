# Native Render G0 Prototype — Standalone GFX11 `IP_GFX` Offscreen PM4 Renderer

Status: **Stage G0A offline prototype complete** (0 live system mutations, 0 IOKit calls, 0 GPU
submissions, 0 `WindowServer` touches).

Base: `origin/main` (`72e9d170`). Executes the G0 recommendation from
`docs/WINDOWSERVER-NATIVE-RENDER-AUDIT.md` (Item 116) without modifying any kernel code
(`kKextBuild` remains `36`, where `PhxBringup` already adopts the GFX ring and exposes
`PHX_AMDGPU_HW_IP_GFX` on selector 7) and with zero file overlap against parallel compute/VCN/AIR
branches.

---

## 1. Deliverables & Architecture

| File | Role | Dependencies |
| --- | --- | --- |
| `src/nmplugin/nvmtl_pm4_gfx11_render.h` | Pure-C11 GFX11 `IP_GFX` render PM4 register map, bitfields, public API | `<stdint.h>`, `<stddef.h>` only |
| `src/nmplugin/nvmtl_pm4_gfx11_render.c` | Preamble, viewport/scissor, CB0 `SW_LINEAR`, NGG-VS, PS, `DRAW_INDEX_AUTO`, PWS CB+GL2 flush encoder, reference ACO Wave32 ISA blobs, fail-closed CP packet walker | `<string.h>` only |
| `tools/native_render_g0_probe.c` | Standalone offscreen probe (`--dry-run` default; `--live` explicitly gated & disabled in G0A) | `nvmtl_pm4_gfx11_render.{h,c}` |
| `tests/test_native_render_g0.c` | ASan+UBSan unit test suite (230 assertions: Mesa register pins, format/blend/resolution matrix, negative fail-closed encoder & CP-walk tests) | `nvmtl_pm4_gfx11_render.{h,c}` |
| `Makefile` | Standalone `check-native-render-g0-compile` and `test-native-render-g0` targets | None (offline C11 compiler) |

---

## 2. GFX11 (`gfx1103` Phoenix) Architecture & Mesa Verification

Every register offset, bitfield shift/mask, enum value, and PM4 packet opcode was verified directly
against Mesa (`src/amd/common/sid.h`, `build/src/amd/common/amdgfxregs.h`,
`build/src/amd/common/amd_cp_packets_gfx11.h`, `src/amd/common/ac_cmdbuf.c`,
`src/amd/common/ac_cmdbuf_cp.c`, `src/amd/common/ac_barrier.c`, `src/amd/common/ac_descriptors.c`,
`src/amd/common/ac_formats.c`, `src/amd/common/ac_gpu_info.c`, `src/amd/common/amdgpu_devices.c`,
`src/amd/vulkan/radv_queue.c`, `src/amd/vulkan/radv_cmd_buffer.c`, `src/amd/vulkan/radv_shader.c`,
`src/amd/vulkan/radv_pipeline_graphics.c`).

### 2.1 Critical GFX11 Findings

1. **No legacy HW VS stage on GFX11 — NGG (GS/ES stage) is mandatory:**
   - Legacy `R_00B120_SPI_SHADER_PGM_LO_VS` (`0x00B120`) was removed on GFX11 (`radv_shader.c:2188`:
     `assert(gfx_level < GFX11)`).
   - Vertex shaders execute on `AC_HW_NEXT_GEN_GEOMETRY_SHADER`:
     - Program address: `R_00B320_SPI_SHADER_PGM_LO_ES` / `R_00B324_SPI_SHADER_PGM_HI_ES` (`radv_shader.c:2130`).
     - Resource words: `R_00B228_SPI_SHADER_PGM_RSRC1_GS`, `R_00B22C_SPI_SHADER_PGM_RSRC2_GS`,
       `R_00B21C_SPI_SHADER_PGM_RSRC3_GS`, `R_00B204_SPI_SHADER_PGM_RSRC4_GS`,
       `R_00B200_SPI_SHADER_PGM_CHKSUM_GS` (`radv_cmd_buffer.c:3416-3422, 3526`).
     - Stage enable: `R_028B54_VGT_SHADER_STAGES_EN = 0x06412010` (`ES_EN=REAL`, `PRIMGEN_EN=1`,
       `MAX_PRIMGRP_IN_WAVE=2`, `GS_W32_EN=1`, `PRIMGEN_PASSTHRU_EN=1`, `PRIMGEN_PASSTHRU_NO_MSG=1`;
       `radv_cmd_buffer.c:4172-4196`, `ac_gpu_info.c:348`).
     - Geometry engine: `R_03096C_GE_CNTL = 0x1F810080` (`PRIMS_PER_SUBGRP=128`, `VERTS_PER_SUBGRP=128`,
       `PRIM_GRP_SIZE_GFX11=252`), `R_030980_GE_PC_ALLOC = 0x000001FF` (`OVERSUB_EN=1`,
       `NUM_PC_LINES=255` from Phoenix `pc_lines=1024`), `R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP = 128`,
       `R_028B4C_GE_NGG_SUBGRP_CNTL = 1` (`PRIM_AMP_FACTOR=1`), `R_030998_VGT_GS_OUT_PRIM_TYPE = 2`
       (`TRISTRIP`, UCONFIG on `>= GFX11` per `radv_cmd_buffer.c:3807`).
   - The CP packet-walk validator explicitly **rejects** any write to `0x00B100..0x00B1FF` on GFX11.

2. **Classic register packets (not PACKED pairs) and explicit preamble (no `CLEAR_STATE`):**
   - `ac_gpu_info.c:1200`: `has_set_context_pairs_packed` is restricted to GFX11 dGPUs
     (`has_dedicated_vram`). Phoenix (`gfx1103`, APU: 1 SE, 2 SA, 6 CU/SA = 12 CU, 4 RB) uses
     classic `PKT3_SET_CONTEXT_REG` (`0x69`), `PKT3_SET_SH_REG` (`0x76`), `PKT3_SET_UCONFIG_REG`
     (`0x79`), and `PKT3_SET_UCONFIG_REG_INDEX` (`0x7A`, `idx=1` for `R_030908_VGT_PRIMITIVE_TYPE`).
   - `ac_gpu_info.c:1126`: `has_clear_state` is `false` on `>= GFX11`; `ac_cmdbuf.c:495` explicitly
     initializes the context registers after `PKT3_CONTEXT_CONTROL` (`0x28`). The validator rejects
     `PKT3_CLEAR_STATE` (`0x12`) fail-closed on GFX11.

3. **GFX11 `CB_COLOR0` `SW_LINEAR` 2D layout (`ac_descriptors.c:1305-1512`, `radv_cmd_buffer.c:4955-4966`):**
   - `R_028C70_CB_COLOR0_INFO`: `FORMAT_GFX11` is at bits `[4:0]` (`<< 0`, NOT `<< 2` as on GFX6-10.3).
     `COLOR_8_8_8_8 = 10`, `NUMBER_UNORM = 0`, `BLEND_CLAMP = 1`, `SIMPLE_FLOAT = 1`,
     `COMP_SWAP = SWAP_STD (0)` for `RGBA8_UNORM` (`0x0002800A`) and `SWAP_ALT (1)` for
     `BGRA8_UNORM` (`0x0002880A`).
   - `R_028C74_CB_COLOR0_ATTRIB`: `NUM_FRAGMENTS_GFX11` at bits `[1:0]`, `FORCE_DST_ALPHA_1_GFX11` at bit `2`.
   - `R_028C78_CB_COLOR0_FDCC_CONTROL = 0` (DCC disabled for `SW_LINEAR`).
   - `R_028C60_CB_COLOR0_BASE = va >> 8`, `R_028E40_CB_COLOR0_BASE_EXT = (va >> 40) & 0xFF`.
   - `R_028EC0_CB_COLOR0_ATTRIB2`: `MIP0_HEIGHT = height - 1`, `MIP0_WIDTH = (pitch_bytes / 4) - 1`,
     `MAX_MIP = 0`. Linear custom row pitch requires **256-byte alignment** (`ac_descriptors.c:1411`).
   - `R_028EE0_CB_COLOR0_ATTRIB3`: `MIP0_DEPTH = 1`, `COLOR_SW_MODE = ADDR_SW_LINEAR (0)`,
     `RESOURCE_TYPE = ADDR_RSRC_TEX_2D (1)`.
   - Blend presets (`R_028780_CB_BLEND0_CONTROL` + `R_028760_SX_MRT0_BLEND_OPT`):
     - `OPAQUE`: `0x00000000` (`OPT_COMB_BLEND_DISABLED`)
     - `PREMUL_SRCOVER`: `0x65010501` (`ONE + ONE_MINUS_SRC_ALPHA`, matching WindowServer premultiplied compositing)
     - `SRC_ALPHA_OVER`: `0x65010504` (`SRC_ALPHA + ONE_MINUS_SRC_ALPHA`, alpha `ONE + ONE_MINUS_SRC_ALPHA`)

4. **GFX11 Post-Draw CB + GL2 Synchronization (`ac_barrier.c:152-210`, `ac_cmdbuf_cp.c:165-234`):**
   - `PKT3_EVENT_WRITE(V_028A90_FLUSH_AND_INV_CB_META)` (`0x2E`)
   - `PKT3_RELEASE_MEM` (PWS): `w1 = 0x8070352D` (`FLUSH_AND_INV_CB_DATA_TS=45 | EOP=5 | GLM_WB | GLM_INV | GL2_INV | GL2_WB | SEQ=FORWARD | PWS_ENABLE`)
   - `PKT3_ACQUIRE_MEM` (PWS): `w1 = 0x00022800` (`CP_ME=5 | TS_SELECT=0 | PWS_ENA2=1 | PWS_COUNT=0`), `w6 = 0x80000000` (`PWS_ENA=1`)

---

## 3. Reference GFX11 Wave32 Shaders (Compiled via Mesa ACO)

Both reference shaders were compiled offline from NIR through Mesa's `ac_nir_lower_ngg_nogs` /
`ac_nir_lower_ps_late` / `aco_compile_shader` targeting `GFX11` / `CHIP_PHOENIX` / `Wave32` and
checked into `src/nmplugin/nvmtl_pm4_gfx11_render.c`.

### 3.1 Fullscreen-Triangle NGG-VS (`k_ref_fullscreen_ngg_vs_isa`, 34 dwords / 116 exec bytes)

Generates clip-space vertices `(-1,-1,0,1)`, `(3,-1,0,1)`, `(-1,3,0,1)` directly from `vertex_id`
(`v5`) with zero vertex buffers, zero LDS, zero user SGPRs, and `PRIMGEN_PASSTHRU_NO_MSG=1`:

- **RSRC1_GS**: `0x082C0001` (`VGPRS=1` [16 VGPRs, Wave32], `FLOAT_MODE=0xC0`, `DX10_CLAMP=1`, `WGP_MODE=1`, `GS_VGPR_COMP_CNT=0`)
- **RSRC2_GS**: `0x00000000` (`USER_SGPR=0`, `ES_VGPR_COMP_CNT=0`, `LDS_SIZE=0`)
- **RSRC3_GS**: `0x003FFFFD` (`CU_EN=0xFFFD` [CU1 masked for late_alloc per `ac_shader_util.c:829`], `WAVE_LIMIT=0x3F`)
- **RSRC4_GS**: `0x01BF0001` (`CU_EN_GFX11=1`, `LATE_ALLOC_GS=63`, `INST_PREF_SIZE=3`)

```text
BB0:
  s_setprio imm:3
  s0 = s_lshl_b32 s3, 8                    ; s3 = merged_wave_info
  s_delay_alu salu_cycle_1
  exec_lo = s_bfe_u32 -1, s0               ; primitive thread mask
  s_cbranch_execz BB6
BB1:
  exp prim v0, off, off, off done          ; passthrough prim export (no GS_ALLOC_REQ msg)
BB6:
  s[0:1] = s_bfm_b64 s3, 0                 ; vertex thread mask
  s_waitcnt expcnt(0)
  s_delay_alu salu_cycle_1
  exec_lo = s_mov_b32 s0
  s_cbranch_execz BB12
BB7:
  v0 = v_and_b32 1, v5                     ; v5 = vertex_id
  v5 = v_and_b32 2, v5
  v4 = v_dual_mov_b32 1.0 :: v3 = v_dual_mov_b32 0.0
  s_delay_alu valu_dep_3
  vcc_lo = v_cmp_lg_i32 0, v0
  s0     = v_cmp_lg_i32 0, v5
  v1 = v_cndmask_b32 -1.0, 3.0, vcc_lo     ; pos.x
  v2 = v_cndmask_b32 -1.0, 3.0, s0         ; pos.y
  exp pos0 v1, v2, v3, v4 done
BB12:
  s_endpgm                                 ; + 5x 0xBF9F0000 s_code_end pad
```

### 3.2 Solid-Color PS (`k_ref_solid_ps_isa`, 12 dwords / 28 exec bytes)

Reads linear `float32` RGBA from user SGPRs `SPI_SHADER_USER_DATA_PS_0..3` (`s0..s3`; `s4` is
`prim_mask`), packs to `FP16_ABGR`, and exports to `MRT0` (`SPI_SHADER_COL_FORMAT = 4`, RB+
`SX_PS_DOWNCONVERT = SX_RT_EXPORT_8_8_8_8`, `SX_BLEND_OPT_EPSILON = 8BIT_FORMAT_0_5`):

- **RSRC1_PS**: `0x002C0001` (`VGPRS=1` [16 VGPRs, Wave32], `FLOAT_MODE=0xC0`, `DX10_CLAMP=1`)
- **RSRC2_PS**: `0x00000008` (`USER_SGPR=4`)
- **RSRC3_PS**: `0x007F003F` (`CU_EN=0x003F` [6 CU/SA Phoenix], `WAVE_LIMIT=0x3F`, `LDS_GROUP_SIZE_GFX11=1`)
- **RSRC4_PS**: `0x00020000` (`CU_EN=0`, `INST_PREF_SIZE=2`)
- **SPI_PS_INPUT_ENA / ADDR**: `0x00000002` (`PERSP_CENTER_ENA=1`; GFX11 hardware requires at least one interpolant bit set per `radv_shader.c:3999`)
- **SPI_PS_IN_CONTROL**: `0x00008000` (`NUM_INTERP=0`, `PS_W32_EN=1`)

```text
BB0:
  v0 = v_cvt_pkrtz_f16_f32 s0, s1          ; pack (R, G) -> fp16x2
  v1 = v_cvt_pkrtz_f16_f32 s2, s3          ; pack (B, A) -> fp16x2
  exp mrt0 v0, v1, off, off compr done vm  ; FP16_ABGR export
  s_endpgm                                 ; + 5x 0xBF9F0000 s_code_end pad
```

---

## 4. Connection to P2 (`T#`/`S#`) -> G0.5 (Textured Quad) -> G1 (WindowServer)

- **G0A (this PR):** Proves the pure-C GFX11 `IP_GFX` graphics PM4 stream, NGG-VS + PS ABI,
  `SW_LINEAR` CB0 encoding, RB+ blend presets, PWS CB+GL2 flush, and fail-closed CP packet-walk
  validator offline.
- **G0B (authorized live smoke, next gate):** Submit the validated G0 IB through `PhxNativeABI`
  selector 7 (`PHX_AMDGPU_HW_IP_GFX = 0`) into a VMID B `SW_LINEAR` BO, wait on selector 8, verify
  zero fault/hang/reset drift, and compare pixel readback byte-exact against expected `BGRA8`/`RGBA8`.
- **G0.5 (textured quad, joining parallel P2 `T#`/`S#` work):**
  - Replace the 4 solid-color PS user SGPRs (`SPI_SHADER_USER_DATA_PS_0..3`) with a 64-bit GPU VA
    pointing to a VMID B descriptor table containing a P2 `SQ_IMG_RSRC_WORD0..7` (`T#`) and
    `SQ_IMG_SMPL_WORD0..3` (`S#`), plus an NGG-VS UV export (`SPI_VS_OUT_CONFIG.NO_PC_EXPORT=0`,
    `VS_EXPORT_COUNT=0` [1 param], `SPI_PS_IN_CONTROL.NUM_INTERP=1`, `SPI_PS_INPUT_CNTL_0`).
  - Reuses the exact same `nvmtl_gfx11_emit_preamble`, `nvmtl_gfx11_emit_cb0` (including
    `PREMUL_SRCOVER`), `nvmtl_gfx11_emit_draw_auto`, and `nvmtl_gfx11_emit_cb_flush`.
- **G1 (conditional WindowServer simple-2D fast path):** Gated on G0B/G0.5 proving byte-exact
  output and lower CPU encode+submit cost than RADV, plus selector-22/23 surfshare ticket
  integration and explicit opt-in / kill-switch.

---

## 5. Offline Verification Evidence

Executed strictly offline with `nice -n 15 make -j2` (0 GPU submissions, 0 live file edits):

```text
$ nice -n 15 make -j2 check-native-render-g0-compile test-native-render-g0
check-native-render-g0-compile: OK (3 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)
test_native_render_g0: 230 passed, 0 failed
native_render_g0_probe: DRY-RUN PASS (0 IOKit calls, 0 GPU submissions)
  target: 256x256 pitch=1024B format=BGRA8_UNORM blend=0 rt_va=0x000100100000
  color:  RGBA=(0.250, 0.500, 0.750, 1.000)
  ngg_vs: va=0x000100010000 ndw=34 exec=116B rsrc1=0x082C0001 rsrc2=0x00000000 rsrc3=0x003FFFFD rsrc4=0x01BF0001
  ps:     va=0x000100010100 ndw=12 exec=28B rsrc1=0x002C0001 rsrc2=0x00000008 rsrc3=0x007F003F rsrc4=0x00020000
  ib:     ndw=435 (1740 bytes) packets=128 ctx_regs=117 sh_regs=33 ucfg_regs=13 draws=1
  checks: context_ctrl=1 cb0=1 ngg_gs=1 ps=1 draw=1 cb_flush=1
test-native-render-g0: OK (ASan+UBSan unit suite + dry-run probe, 0 GPU submissions)
```
