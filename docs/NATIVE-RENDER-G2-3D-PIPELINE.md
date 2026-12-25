# Native Render G2: GFX11 3D Graphics Pipeline & Standalone 3D Probe (Item 159 + Item 161)

> **Status:** Offline Pure-C11 Foundation + GFX11 Hardware ABI Alignment + Dual-Tree 3D Stage 3 Shaders + Standalone `native_render_g2_probe` (strictly offline: zero live GPU submissions, zero system mutations in Item 161).
> **Files:** `src/nmplugin/nvmtl_native_render_g2.{h,c}`, `tests/test_native_render_g2.c`, `tools/native_render_g2_probe.c`, `tests/test_native_render_g2_probe.c`, `tests/test_stage3_3d_fixtures.py`, `tests/fixtures/stage3_air/gfx_{vs_3d_vbo_color,ps_3d_vertex_color,ps_3d_mrt2_color}.ll`, `tools/stage3_air_nir_poc/air_nir_{internal.h,frontend.c,compiler.c}`.

## 1. Overview & Motivation

Native Render G0 (`nvmtl_pm4_gfx11_render.{h,c}`), G0.5 (`nvmtl_native_render_g05.{h,c}`), and G1 (`nvmtl_native_render_g1_*.{h,c}`) proved standalone GFX11 (`gfx1103` Phoenix) `IP_GFX` 2D compositing (solid fills, linear textured quads, rounded-rect clip masks, single-RT color blending). **Native Render G2** extends this standalone pure-C11 PM4 stack into **3D graphics rendering** with:

1. **Depth / Stencil (`DB`)** — D32F, D24S8, and D32F+S8 depth-stencil attachments, full compare ops (`NEVER..ALWAYS`), depth write toggle, front/back stencil ops & reference/mask registers, and GFX11 `ITERATE_256=1` compliance with mandatory `SW_64KB_Z_X` (24) tiled Z/S surfaces.
2. **Vertex Buffer (`V#`) & Index Buffer (`IBO`)** — GFX11 128-bit `SQ_BUF_RSRC_WORD0..3` VBO descriptors, 3D viewport/clip/cull state (`PA_CL_VTE_CNTL`, `PA_CL_CLIP_CNTL`, `PA_SU_SC_MODE_CNTL`), and indexed draws via GFX11 `R_03090C_VGT_INDEX_TYPE` (`SET_UCONFIG_REG_INDEX` idx=2) + `PKT3_DRAW_INDEX_2` (`0x27`) with `base_vertex` (`GE_INDX_OFFSET`) & `instance_count`, alongside non-indexed `PKT3_DRAW_INDEX_AUTO` (`0x2D`).
3. **Multiple Render Targets (`MRT`, `CB_COLOR0..3`)** — Up to 4 simultaneous color targets (`RGBA8_UNORM`, `BGRA8_UNORM`, `RGBA8_SRGB`, `RGBA16_FLOAT`, `RGBA32_FLOAT`), per-RT blend controls (`CB_BLEND0..3_CONTROL` + `SX_MRT0..3_BLEND_OPT`), `CB_TARGET_MASK`/`CB_SHADER_MASK` parity, and explicit disabling of unused CB slots.
4. **GFX11 Cold-State Safety Preamble (PR #113 + Scratch/Attr-Ring)** — Inherits `PA_SC_VRS_OVERRIDE_CNTL=0` + `GE_VRS_RATE=0` (1x1 VRS reset) and 1x MSAA sample-location/centroid-priority reset, adds 48-bit `SPI_ATTRIBUTE_RING_BASE` (`VA[47:16]`, supporting `0xFFFF800000000000 -> 0x80000000`) and `SPI_TMPRING_SIZE` + `SPI_GFX_SCRATCH_BASE_LO/HI`.
5. **Fail-Closed Eligibility Gate, Strict CP Validator, & Software 3D Golden Rasterizer** — Deterministic CPU reference with Z-buffer, stencil test, CW/CCW backface culling, `base_vertex` indexed meshes, and 2-RT MRT output.

**Item 161** aligns G2 with the 5 GFX11 hardware invariants proven by live 780M G1 runs (PR #117 + #119), fixes the GFX11 DB `SW_MODE` tiling requirement found in the Mesa audit, extends Stage 3 AIR->NIR with minimal MRT0+MRT1 support plus 3D fixtures, and adds the standalone 4-scene 3D probe `native_render_g2_probe`.

---

## 2. Verified GFX11 (`gfx1103`) Register & Packet Reference

Every register offset, bitfield shift, enum value, and PM4 packet layout was cross-checked directly against Mesa's GFX11 headers (`amdgfxregs.h`, `amd_cp_packets_gfx11.h`, `sid.h`, `gfx11addrlib.h`, `ac_surface.c`, `ac_descriptors.c`, `ac_cmdbuf_cp.c`, `ac_barrier.c`, `radv_cmd_buffer.c`).

### 2.1 GFX11 Hardware Invariants Enforced by G2 (Item 161)

| # | Invariant | G2 Implementation | Negative Tests |
|---|---|---|---|
| 1 | **Dynamic `GE_PC_ALLOC` from VS `RSRC4` `LATE_ALLOC_GS`** | `late_alloc = (vs.rsrc4 >> 16) & 0x7F`; `late_alloc == 0` emits `OVERSUB_EN=0, NUM_PC_LINES=0` (`GE_PC_ALLOC=0x00000000`); `late_alloc > 0` emits `OVERSUB_EN=1, NUM_PC_LINES=255` (256 PC lines). Reproduces PR #117. | `late_alloc=0` asserts `ge_pc_alloc_val == 0` and `OVERSUB_EN=0`; `late_alloc>0` path verified in unit tests. |
| 2 | **Split PWS flush `RELEASE_MEM` + separate 64-bit EOP fence `RELEASE_MEM`** | Post-pass flush emits: (A) PWS flush `RELEASE_MEM` with `PWS_ENABLE=1`, `DATA_SEL=NONE`, `w2..w7=0` (zero address/data); then PWS `ACQUIRE_MEM` (`CP_ME`); then (B) when `fence_va != 0`, a separate non-PWS 64-bit EOP fence `RELEASE_MEM` with `PWS_ENABLE=0`, `DATA_SEL=64BIT`, `BOTTOM_OF_PIPE_TS`, 8B-aligned VA + 64-bit sequence. Validator rejects any `RELEASE_MEM` combining `PWS_ENABLE=1` with non-zero `DST_SEL`/`INT_SEL`/`DATA_SEL` (`w2 != 0`), and rejects a 64-bit fence not preceded by PWS flush + PWS `ACQUIRE_MEM`. | Merged PWS+64-bit fence rejection at exact `w2` dword; fence-before-`ACQUIRE_MEM` rejection; split packet ordering/payload scan across all 3 render scenes. |
| 3 | **`SPI_PS_INPUT_ENA` / `SPI_PS_INPUT_ADDR` valid bits** | Both classifier (`nvmtl_g2_classify_pass`) and IB validator enforce: `(v & 0x00FF) != 0` (at least one of `PERSP_*` [0..3], `LINEAR_*` [4..6], or `LINE_STIPPLE_TEX_ENA` [7]); if `POS_W_FLOAT_ENA` (bit 11 = `0x800`) is set, `(v & 0x000F) != 0` (at least one `PERSP_*` bit). | `0x0F00` and `0x1000` rejected with `NVMTL_G2_REJECT_SHADER_META` and 0 dwords; `0x0880` (POS_W without PERSP) rejected; `0x0802` accepted. |
| 4 | **GFX11 DB `SW_MODE` tiling requirement** | Mesa `gfx11addrlib.h` `Gfx11ZSwModeMask = (1 << ADDR_SW_64KB_Z_X) | (1 << ADDR_SW_256KB_Z_X)`. **`ADDR_SW_LINEAR` (0) is unsupported for GFX11 Z/S surfaces.** G2 requires `SW_MODE = 24` (`SW_64KB_Z_X`) and 64 KiB-aligned `DB_Z_*_BASE` / `DB_STENCIL_*_BASE` VAs (`NVMTL_G2_DEPTH_BASE_ALIGN = 0x10000`); linear `0` and `256KB_Z_X` (28) are rejected fail-closed by the classifier (`NVMTL_G2_REJECT_DEPTH_GEOMETRY`), and the validator rejects any active `DB_Z_INFO`/`DB_STENCIL_INFO` with `SW_MODE=0`. `DB_Z_INFO` retains `ITERATE_256=1`. | Classifier rejects linear `SW_MODE=0`, `SW_MODE=28`, and non-64KiB-aligned depth VA with 0 dwords; validator rejects patched `DB_Z_INFO SW_MODE=0` IB. |
| 5 | **IBO / VBO / CB / register audit vs. Mesa GFX11** | `VGT_INDEX_TYPE` via `SET_UCONFIG_REG_INDEX` idx=2 (`V_7A1_INDEX_TYPE`) + `PKT3_DRAW_INDEX_2` (5 payload dwords, `DI_SRC_SEL_DMA`) + `GE_INDX_OFFSET` matches `radv_cmd_buffer.c`; no change needed. `SPI_BARYC_CNTL` is now explicitly emitted (`pos_float_location=2` = sample for shaders without `frag_pos`, encoded `0x00020000`) and validator-tracked. `DB_SHADER_CONTROL` (`EARLY_Z_THEN_LATE_Z`, `KILL_ENABLE`, `Z_EXPORT_ENABLE`), `PA_SC_SHADER_CONTROL`, `PA_CL_VTE_CNTL=0x43F`, `PA_SC_VRS_OVERRIDE_CNTL=0`, `GE_VRS_RATE=0`, `SPI_TMPRING_SIZE`/`SPI_GFX_SCRATCH_BASE`, `SPI_ATTRIBUTE_RING_BASE` (`(va >> 16) & 0xFFFFFFFF`), and `CB_COLORi_ATTRIB2` linear pitch (`MIP0_WIDTH` in pixels) + `ATTRIB3` (`SW_LINEAR`) were re-audited against `radv_gfx11_emit_fb_color_state`; BGRA8 uses `COMP_SWAP=SWAP_ALT` so hardware memory order is B,G,R,A. | 3-scene IB validator metadata checks, packet payload scans, and software-vs-hardware BGRA/RGBA readback comparator tests. |

> **Depth initialization note:** G2 emits `DB_DEPTH_CLEAR` / `DB_STENCIL_CLEAR` but keeps `DB_RENDER_CONTROL` in normal-render mode (`0x60`, both `*_CLEAR_ENABLE` bits 0). On GFX11 those bits are a clear-pass mode that overrides the normal depth/stencil test/write path; Mesa RADV never sets them. `MTLLoadActionClear` is honoured by filling the host-mapped VMID-B plane (`fill_native`, invariant under `SW_64KB_Z_X`). The probe CPU-prefills its standalone D32F BO with `0x3F800000` (`1.0f`); the software golden rasterizer initializes depth to `1.0f` as well.

### 2.2 Depth / Stencil (`DB`) Context Registers (GFX11 Non-Packed Path)

| Register | Address | GFX11 Encoding / Notes | Mesa Reference |
|---|---|---|---|
| `DB_RENDER_CONTROL` | `0x028000` | `0x60`: `DEPTH_COMPRESS_DISABLE(1)<<6 \| STENCIL_COMPRESS_DISABLE(1)<<5` (HTILE off). `DEPTH_CLEAR_ENABLE[0]` / `STENCIL_CLEAR_ENABLE[1]` MUST stay 0 (GFX11 clear-pass mode; W13-NM1). | `amdgfxregs.h:9408`, `radv_cmd_buffer.c:5169-5220` |
| `DB_DEPTH_VIEW` | `0x028008` | `SLICE_START[10:0]`, `SLICE_MAX[23:13]`, `Z_READ_ONLY[24]`, `STENCIL_READ_ONLY[25]`, `MIPID_GFX9[29:26]` | `amdgfxregs.h:9514`, `ac_descriptors.c:1024` |
| `DB_RENDER_OVERRIDE` | `0x02800C` | `FORCE_HIZ_ENABLE(FORCE_DISABLE=2)<<0`, `FORCE_HIS_ENABLE0/1(2)` | `amdgfxregs.h:9540` |
| `DB_DEPTH_SIZE_XY` | `0x02801C` | `X_MAX(width-1)[13:0] \| Y_MAX(height-1)[29:16]` (GFX10–11.5; note legacy `0x028058` is `<= gfx81`) | `amdgfxregs.h:9772`, `ac_descriptors.c:1049` |
| `DB_STENCIL_CLEAR` / `DB_DEPTH_CLEAR` | `0x028028` / `0x02802C` | 8-bit clear stencil / float32 clear depth | `amdgfxregs.h:9810-9815` |
| `DB_Z_INFO` | `0x028040` | `FORMAT[1:0]` (`0=INVALID`, `1=Z_16`, `2=Z_24`, `3=Z_32_FLOAT`), `NUM_SAMPLES[3:2]`, **`SW_MODE[8:4]=24` (`SW_64KB_Z_X`)**, `MAXMIP[19:16]`, **`ITERATE_256[20]=1`** (mandatory on GFX11) | `amdgfxregs.h:10053`, `ac_descriptors.c:1035`, `gfx11addrlib.h` |
| `DB_STENCIL_INFO` | `0x028044` | `FORMAT[0]` (`0=INVALID`, `1=STENCIL_8`), **`SW_MODE[8:4]=24` (`SW_64KB_Z_X`)**, **`ITERATE_256[20]=1`**, `TILE_STENCIL_DISABLE[29]=0` (Mesa only sets it when HTILE is enabled; G2 always runs HTILE off) | `amdgfxregs.h:10121`, `ac_descriptors.c:1013-1055` |
| `DB_Z_READ_BASE` / `DB_Z_WRITE_BASE` | `0x028048` / `0x028050` | Low 32 bits of `z_va >> 8` (base VA must be 64 KiB aligned for `SW_64KB_Z_X`) | `amdgfxregs.h:10192-10199`, `radv_cmd_buffer.c:5211` |
| `DB_STENCIL_READ_BASE` / `DB_STENCIL_WRITE_BASE` | `0x02804C` / `0x028054` | Low 32 bits of `stencil_va >> 8` (separate GFX11 stencil plane, 64 KiB aligned) | `amdgfxregs.h:10193-10201` |
| `DB_{Z,STENCIL}_{READ,WRITE}_BASE_HI` | `0x028068..0x028074` | `BASE_HI[7:0]` = `(va >> 40) & 0xFF` (plus `DB_HTILE_DATA_BASE_HI` at `0x028078`) | `amdgfxregs.h:10348-10539`, `radv_cmd_buffer.c:5217` |
| `DB_STENCIL_CONTROL` | `0x02842C` | Front `[11:0]` (`FAIL`/`ZPASS`/`ZFAIL`), Back `[23:12]` (`FAIL_BF`/`ZPASS_BF`/`ZFAIL_BF`) | `amdgfxregs.h:11487` |
| `DB_STENCILREFMASK[_BF]` | `0x028430` / `0x028434` | `TESTVAL[7:0] \| MASK[15:8] \| WRITEMASK[23:16] \| OPVAL[31:24]` | `amdgfxregs.h:11523-11550` |
| `DB_DEPTH_CONTROL` | `0x028800` | `STENCIL_EN[0]`, `Z_EN[1]`, `Z_WRITE_EN[2]`, `ZFUNC[6:4]`, `BACKFACE_EN[7]`, `STENCILFUNC[10:8]`, `STENCILFUNC_BF[22:20]` | `amdgfxregs.h:12877` |
| `DB_SHADER_CONTROL` | `0x02880C` | `Z_EXPORT_EN[0]`, `Z_ORDER[5:4]` (`0=LATE_Z`, `1=EARLY_Z_THEN_LATE_Z`), `KILL_EN[6]` | `amdgfxregs.h:13007` |

### 2.3 Vertex Buffer (`V#`), Index Buffer (`IBO`), & 3D Rasterizer Registers

| Register / Packet | Address / Opcode | GFX11 Encoding / Notes | Mesa Reference |
|---|---|---|---|
| `SQ_BUF_RSRC_WORD0..3` (`V#`) | 128-bit descriptor | `W0=va[31:0]`, `W1=va[47:32] \| STRIDE[29:16] \| SWIZZLE_EN_GFX11[31:30]`, `W2=size`, `W3=DST_SEL[11:0] \| FORMAT_GFX10[18:12] \| OOB_SELECT[29:28]` | `amdgfxregs.h:5446-5890`, `ac_descriptors.c:820-885` |
| `PA_CL_CLIP_CNTL` | `0x028810` | `DX_CLIP_SPACE_DEF[19]=1` (`[0,1]` Z), `DX_LINEAR_ATTR_CLIP_ENA[24]=1`, `ZCLIP_{NEAR,FAR}_DISABLE[27:26]` | `amdgfxregs.h:13076` |
| `PA_SU_SC_MODE_CNTL` | `0x028814` | `CULL_FRONT[0]`, `CULL_BACK[1]`, `FACE[2]` (`0=CCW`, `1=CW`), `POLYMODE_{FRONT,BACK}_PTYPE=2` (triangles) | `amdgfxregs.h:13168`, `radv_cmd_buffer.c:13364` |
| `PA_CL_VTE_CNTL` | `0x028818` | `0x0000043F`: X/Y/Z viewport scale & offset enabled + `VTX_W0_FMT(1<<10)` | `amdgfxregs.h:13310` |
| `PA_SC_MODE_CNTL_0` | `0x028A48` | 1x `0x22` (`ALTERNATE_RBS_PER_TILE[5] \| VPORT_SCISSOR_ENABLE[1]`), 4x `0x23` (+ `MSAA_ENABLE[0]`) | `amdgfxregs.h:14023`, `radv_cmd_buffer.c:13682-13713` |
| `VGT_INDEX_TYPE` | `0x03090C` (UCONFIG) | Emitted via **`PKT3_SET_UCONFIG_REG_INDEX` (`0x7A`) with `INDEX=2`** (`V_7A1_INDEX_TYPE`); `0=VGT_INDEX_16`, `1=VGT_INDEX_32`. Legacy `PKT3_INDEX_TYPE` (`0x2A`) is GFX6–8 only and rejected on GFX11. | `amdgfxregs.h:17685`, `amd_cp_packets_gfx11.h:1653`, `radv_cmd_buffer.c:7848` |
| `GE_INDX_OFFSET` / `VGT_INSTANCE_BASE_ID` | `0x030928` / `0x030968` | `base_vertex` / `first_instance` | `amdgfxregs.h:17705,17817` |
| `PKT3_DRAW_INDEX_2` | `0x27` (5 payload dw) | `MAX_SIZE`, `INDEX_BASE_LO`, `INDEX_BASE_HI`, `INDEX_COUNT`, `DI_SRC_SEL_DMA(0)` | `amd_cp_packets_gfx11.h:623`, `radv_cmd_buffer.c:11695` |
| `PKT3_DRAW_INDEX_AUTO` | `0x2D` (2 payload dw) | `VERTEX_COUNT`, `DI_SRC_SEL_AUTO_INDEX(2)` | `amd_cp_packets_gfx11.h:630` |
| `SPI_BARYC_CNTL` | `0x0286E0` | `POS_FLOAT_LOCATION[17:16]`: `0` = CENTER, `1` = CENTROID, `2` = SAMPLE, `3` = reserved; `POS_FLOAT_ULC[20]`, `FRONT_FACE_ALL_BITS[24]`. Emitted from `ps.spi_baryc_cntl`. **Wave 18C 1x whitelist** (`nvmtl_gfx11_spi_baryc.h`): `0x00020000` (SAMPLE) is always valid; `0x00000000` (CENTER) is valid only when the PS enables `POS_x/y/z/w_FLOAT_ENA` (`0x00000F00`) in `SPI_PS_INPUT_ENA`/`ADDR` for interpolated inputs (a PS with no interpolated inputs keeps `{0, 0x00020000}`). CENTROID (`0x00010000`), reserved (`0x00030000`), bit 20, bit 24 and any other bit fail closed. | `amdgfxregs.h:12430`, `radv_cmd_buffer.c` |

### 2.4 Multiple Render Targets (`MRT`, `CB_COLOR0..3`) & Cold-State Safety Registers

| Register | Address / Stride | GFX11 Encoding / Notes | Mesa Reference |
|---|---|---|---|
| `CB_COLORi_{BASE,VIEW,INFO,ATTRIB,FDCC,DCC_BASE}` | `CB_COLOR0_* + i * 0x3C` | `i = 0..3`; unused slots explicitly zero `CB_COLORi_INFO` | `amdgfxregs.h:15740-16220`, `radv_cmd_buffer.c:4955` |
| `CB_COLORi_{BASE_EXT,DCC_BASE_EXT,ATTRIB2,ATTRIB3}` | `CB_COLOR0_* + i * 0x04` | `BASE_EXT` = `(va >> 40) & 0xFF`; linear stride via `ATTRIB2.MIP0_WIDTH` (pitch in pixels) + `ATTRIB3.COLOR_SW_MODE(SW_LINEAR)` | `amdgfxregs.h:16323-16485` |
| `CB_TARGET_MASK` / `CB_SHADER_MASK` | `0x028238` / `0x02823C` | 4-bit nibble per RT (`[3:0]`=RT0 .. `[15:12]`=RT3); strict parity enforced by validator (`0xFF` for MRT2) | `amdgfxregs.h:10839-10885` |
| `CB_BLEND0..3_CONTROL` / `SX_MRT0..3_BLEND_OPT` | `0x028780+4*i` / `0x028760+4*i` | Independent per-RT blend (`OPAQUE`, `PREMUL_SRCOVER`, `SRC_ALPHA_OVER`, `ADDITIVE`) | `amdgfxregs.h:12698-12804` |
| `SPI_TMPRING_SIZE` + `SPI_GFX_SCRATCH_BASE_{LO,HI}` | `0x0286E8..0x0286F0` | 3 contiguous context regs (`WAVES[11:0] \| WAVESIZE_256B[29:12]`, `va>>8`, `va>>40`); probe programs 384 waves × 3072 B/wave in a 2 MiB BO | `amdgfxregs.h:12455-12466`, `ac_cmdbuf_cp.c:388` |
| `SPI_ATTRIBUTE_RING_{BASE,SIZE}` | `0x031118` / `0x03111C` | `BASE = (uint32_t)(va >> 16)` (`VA[47:16]`, so `0xFFFF800000000000 -> 0x80000000`); 768 KiB ring | `ac_cmdbuf_cp.c:295-310` |
| `PA_SC_VRS_OVERRIDE_CNTL` / `GE_VRS_RATE` | `0x0283D0` / `0x03098C` | Forced to `0` (PASSTHRU 1x1) before first draw (PR #113 cold-state invariant) | `amdgfxregs.h:11265,17903` |
| Post-Pass DB + CB Coherency Flush | `EVENT_WRITE` + split `RELEASE_MEM` + `ACQUIRE_MEM` | `VGT_FLUSH` + `CACHE_FLUSH_AND_INV_TS` (`20`) when DB active (GFX11 cannot flush `DB_META` standalone per `ac_barrier.c:131-133`), or `FLUSH_AND_INV_CB_META` + `FLUSH_AND_INV_CB_DATA_TS` (`45`) when color-only, followed by Packet A PWS flush (`PWS_ENABLE=1`, `w2=0`) + PWS `ACQUIRE_MEM`, then Packet B separate non-PWS 64-bit EOP fence (`PWS_ENABLE=0`, `DATA_SEL=64BIT`) when `fence_va != 0` | `ac_barrier.c:130-175`, `ac_cmdbuf_cp.c` |

---

## 3. Fail-Closed Eligibility Matrix (`nvmtl_g2_classify_pass`)

`nvmtl_g2_emit_pass()` runs `nvmtl_g2_classify_pass()` before emitting a single dword. Any non-zero `reject_mask` bit refuses emission atomically (leaving `ib->ndw` unchanged) so callers fall back cleanly to RADV:

| Feature / Precondition | G2 Prototype Status | Reject Bit if Violated |
|---|---|---|
| `sample_count == 1` only (G2 is 1x `SW_LINEAR`; Wave 14C fix #1: GFX11 MSAA requires tiled addrlib geometry `SW_64KB_R_X` + `SQ_RSRC_IMG_2D_MSAA`, so 4x MSAA and any resolve store action fail closed to RADV with `NVMTL_G2_FB_UNSUPPORTED_RESOLVE` = `0x800`) | **1x only**; 2x/4x/8x MSAA and resolve rejected | `NVMTL_G2_REJECT_MSAA_UNSUPPORTED` / `NVMTL_G2_REJECT_RESOLVE` |
| MRT 1..4 color targets (or depth-only pass) | **Supported** | `NVMTL_G2_REJECT_MRT_COUNT` |
| `RGBA8_UNORM`, `BGRA8_UNORM`, `RGBA8_SRGB`, `BGRA8_SRGB`, `R8_UNORM`, `RG8_UNORM`, `RGBA16_FLOAT`, `RGBA32_FLOAT` (`SW_LINEAR`, 256B aligned; R8/RG8 use `FORCE_DST_ALPHA_1`; float uses `ROUND_MODE=1`) | **Supported** | `NVMTL_G2_REJECT_COLOR_FORMAT` / `NVMTL_G2_REJECT_COLOR_GEOMETRY` |
| Depth/Stencil `D32F`, `D24S8`, `D32F_S8`, and 1x depth-only `D16` (`Depth16Unorm`, `Z_16`, 16-bit host clear) with **64 KiB-aligned Z/S planes and `SW_64KB_Z_X` (24)** (`SW_MODE=0` linear and `28` rejected) | **Supported**; 4x D16 and Depth16+stencil rejected | `NVMTL_G2_REJECT_DEPTH_FORMAT` / `NVMTL_G2_REJECT_DEPTH_GEOMETRY` / `NVMTL_G2_REJECT_DEPTH_STATE` |
| Wave32 NGG-VS + Wave32 PS (`isa_va` 256B aligned, valid `spi_ps_input_ena/addr`: low byte nonzero, POS_W requires PERSP, MRT col format & mask) | **Supported** | `NVMTL_G2_REJECT_SHADER_META` |
| Up to 8 VBO `V#` descriptors + `UINT16`/`UINT32` IBO (`PKT3_DRAW_INDEX_2`) or non-indexed (`DRAW_INDEX_AUTO`) | **Supported** | `NVMTL_G2_REJECT_VBO_DESC` / `NVMTL_G2_REJECT_IBO_DESC` |
| High-window 64 KiB aligned `SPI_ATTRIBUTE_RING` when `vs_param_exports > 0` | **Supported** | `NVMTL_G2_REJECT_ATTR_RING` |
| Graphics scratch (`SPI_TMPRING_SIZE` + `SPI_GFX_SCRATCH_BASE`) when `SCRATCH_EN=1` | **Supported** | `NVMTL_G2_REJECT_SCRATCH` |
| Tessellation / Geometry / Mesh / Task shaders | **Rejected (fail-closed -> RADV)** | `NVMTL_G2_REJECT_UNSUPPORTED_STAGE` |

`nvmtl_g2_validate_ib()` independently rejects any IB violating: packet framing / non-compute, VRS 1x1 & sample-loc reset, `SPI_PS_INPUT_ENA/ADDR` invariant, non-zero attribute ring when VS exports, CB mask parity, active `DB_Z_INFO`/`DB_STENCIL_INFO` with `SW_MODE=0` or non-64KiB aligned base, `DB_Z_INFO` missing `ITERATE_256=1`, merged `PWS_ENABLE=1` + `DATA_SEL != 0` `RELEASE_MEM`, and missing split `VGT_FLUSH` -> PWS flush `RELEASE_MEM` -> PWS `ACQUIRE_MEM` -> 64-bit EOP fence ordering.

---

## 4. Stage 3 AIR -> NIR 3D Graphics Extension & Dual-Tree 3D Fixtures

Minimal extension in `tools/stage3_air_nir_poc/` (no loader/file-boundary changes):

- **Up to 2 render targets (`MRT0` + `MRT1`)**: `air.render_target` metadata accepts `rt_index` 0..1; fragment output stores map to `FRAG_RESULT_DATA0 + rt`; targets beyond `MRT1` still fail closed.
- **`ps_num_mrt` metadata**: single-RT shaders keep `ps_spi_col_format = 0x04`, `early_opts.color_mask = 0xF`, `cb_shader_mask = 0x0F` (100% byte-identical to Phase 9). MRT2 shaders set `ps_spi_col_format = 0x44` (`FP16_ABGR << 0 | FP16_ABGR << 4`), `early_opts.color_mask = 0xFF`, `cb_shader_mask = 0xFF`.
- **VS VBO BDA**: existing `air.buffer` (`ptr addrspace(1)` indexed by `air.vertex_id`) handling already lowers to `USER_DATA_GS[0..1]` (`s[8:9]`); the NGG-VS prologue keeps the attribute-ring V# at `s[10:13]` shifted to `s[12:15]` for scratch access, matching PR #119.

Three MIT-licensed synthetic 3D fixtures (`tests/fixtures/stage3_air/`):

| Fixture | Stage | ISAs (dw / bytes) | VGPR / SGPR | User SGPR / Scratch | RSRC1..4 | SPI / PS metadata |
|---|---|---|---|---|---|---|
| `gfx_vs_3d_vbo_color.ll` | NGG-VS | 156 / 624 | 32 / 108 | 6 / 3072 B | `082C0003 / 0000000D / 003FFFFF / 03800001` (`late_alloc=0`) | `params=1`, `attr_ring=1`, `vs_out_cfg=0`, `pos_fmt=4` |
| `gfx_ps_3d_vertex_color.ll` | PS | 30 / 120 | 16 / 108 | 0 / 0 | `002CC001 / 00000000 / 007F003F / 00030000` | `ps_in_ena/addr=0x2` (PERSP_CENTER attr0), `ps_in_ctrl=0x8001`, `col_fmt=0x04`, `cb_mask=0x0F`, `baryc=0x20000`, `db_ctrl=0x10`, `interp=1` |
| `gfx_ps_3d_mrt2_color.ll` | PS MRT2 | 152 / 608 | 32 / 108 | 0 / 3072 B | `002C0003 / 00000001 / 007F003F / 00070000` | `ps_in_ena/addr=0x2`, `ps_in_ctrl=0x8001`, `col_fmt=0x44`, `cb_mask=0xFF`, `baryc=0x20000`, `db_ctrl=0x10`, `interp=1` |

Verified on **both Mesa trees** (`build-dbg` and `build`):
- 0 ACO diagnostics (stderr empty) on all 3 new 3D fixtures and all 4 existing Phase 9 fixtures;
- 100% byte parity between `build-dbg` and `build` (canonical `--dump-isa` SHA-256 pinned in `tests/test_stage3_3d_fixtures.py`);
- all 4 existing Phase 9 fixtures (`gfx_vs_quad_pos_uv`, `gfx_ps_solid_color`, `gfx_ps_textured_quad`, `gfx_ps_rounded_rect_mask`) remain **100% byte-identical** to `origin/main` (`9770450`);
- ASM inspection (`AIR_NIR_DUMP_ASM=1`):
  - VS: `global_load_dwordx4 ... s[8-9]` (+offset 16) reads `pos`/`color` from VBO BDA; `buffer_store_dwordx4 ... s[12-15] ... idxen swizzled` writes attr ring; `scratch_store_dword` for 3072 B scratch; `exp ... done pos0`; `s_endpgm`.
  - Vertex-color PS: `lds_param_load ... attr0.{x,y,z,w}`, `v_interp_p10_f32_inreg`, `v_fma_mix`, `exp ... done vm mrt0`, `s_endpgm`; no unconditional discard.
  - MRT2 PS: `lds_param_load`, `v_interp_p10_f32_inreg` + `v_interp_p2_f32_inreg`, struct-return scratch spill 3072 B, `v_cvt_pkrtz_f16_f32`, `exp ... mrt0` + `exp ... done vm mrt1`, `s_endpgm`.

---

## 5. Standalone `tools/native_render_g2_probe.c` & Offline Unit Tests

`native_render_g2_probe` embeds the dual-tree verified Wave32 ISAs and exact metadata for all 3 shaders, builds complete G2 3D IP_GFX passes per scene, validates every IB with `nvmtl_g2_validate_ib()`, and runs the deterministic software golden rasterizer. **In `--dry-run` (default) it makes 0 IOKit calls and 0 GPU submissions.**

| Scene | CLI alias | Dry-run coverage | Emitted IB |
|---|---|---|---|
| `3d-indexed-triangle-color` | `--scene indexed` | Indexed VBO + 16-bit IBO (`PKT3_DRAW_INDEX_2`, `base_vertex=1`), interpolated vertex colors, CW front / CCW culled backface, single BGRA8 256×256 RT | 579 dw, 163 pkts, `attr_base=0x80000000`, `GE_PC_ALLOC=0`, `SPI_BARYC_CNTL=0x20000`, split fence |
| `3d-depth-occlusion` | `--scene depth` | 3 non-indexed draws: far `z=0.8` blue, near `z=0.2` red, behind `z=0.9` green; D32F `SW_64KB_Z_X` (24), `LESS`, depth test+write, `DB_Z_INFO=0x00100183` | 831 dw, 235 pkts, `attr_base=0x8000000C`, `GE_PC_ALLOC=0`, DB flush event, split fence |
| `3d-mrt2-dual-target` | `--scene mrt2` | Simultaneous 2-RT MRT (`MRT0` vertex color, `MRT1` complementary `(1-r, 1-g, 1-b, 1)`), both BGRA8 256×256, `CB_TARGET_MASK/CB_SHADER_MASK=0xFF`, `SPI_SHADER_COL_FORMAT=0x44` | 594 dw, 168 pkts, `cb_bases=0x3`, `col_fmt=0x44`, `attr_base=0x80000018`, split fence |
| `3d-fallback-rejection` | `--scene fallback` | Fail-closed gate: MSAA 4x, `SPI_PS_INPUT_ENA/ADDR=0x0F00` and `0x1000` rejected with 0 dwords; merged PWS+64-bit fence `RELEASE_MEM` rejected by validator (`dw=552`) | 0 dw on rejects; exact reason string checked |

**Safety architecture (mirrors G1):**
- `--dry-run` default, `--live` requires BOTH `--live` and `--i-understand-live-gpu`; `--live` without ack exits **3** before any IOKit call (0 IOKit calls, 0 GPU submissions).
- Gated `--live` path (NOT executed in Item 161): 7 fault sysctl guards (`debug.phx_pm_errors`, `phx_hang_kills`, `phx_soft_resets`, `phx_uma_vram_faults`, `phxfb_zc_faults`, `phx_vcn_errors`, `phx_vcn_resets`), WindowServer PID stability snapshot, `kext_build == 36` check, VMID B GTT BO allocation (8 KiB ISA, 768 KiB high-window attr ring, 2 MiB scratch, 4 KiB VBO/IBO, 256 KiB RT0/RT1, 256 KiB 64 KiB-aligned D32F depth, 4 KiB fence, 16 KiB IB), CPU prefills (BGRA clear + depth all `1.0f`), validates before submit, waits on 64-bit fence, compares hardware BGRA readback against software RGBA with LSB tolerance, verifies depth BO changed, frees all BOs and asserts zero live BO leaks, and checks zero health drift.
- CLI options: `--dry-run`, `--suite`, `--scene/--case <name>`, `--verbose/-v`, `--tol <0..255>`, `--no-pad-check`, `--timeout-ms <1..10000>`, `--live`, `--i-understand-live-gpu`, `--help/-h`; exit codes 0 (OK), 1 (encode), 2 (args), 3 (live no ack), 4 (preflight build), 5 (transport/BO), 7 (submit/wait), 8 (readback), 9 (health drift).

**Offline test suites:**
- `tests/test_native_render_g2.c` (ASan+UBSan): **138 passed, 0 failed** — 3D Z-occlusion, indexed `UINT16`/`UINT32` + `GE_INDX_OFFSET`, culling, MRT 2/4-RT, cold-state, stencil, fail-closed rejections, plus Item 161 negative tests (merged PWS+fence rejection, `SPI_PS_INPUT_ENA` `0x0F00`/`0x1000`/`0x0880` rejection, dynamic `GE_PC_ALLOC` for `late_alloc == 0` vs `> 0`, split PWS flush + 64-bit fence ordering, `SPI_BARYC_CNTL`, DB `SW_MODE=0`/`28` and alignment rejection).
- `tests/test_native_render_g2_probe.c` (ASan+UBSan): **234 passed, 0 failed** — ISA blob integrity & descriptor metadata pinning, all 3 render scenes' PM4 emission + validator + split-packet scan + `check_vinfo`, software golden renders (including depth-disabled control and MRT complement) with corruption detection, BGRA/RGBA readback tolerance diagnostics, fallback rejection gates, merged PWS+fence and fence-before-`ACQUIRE_MEM` validator rejections, CLI gate, and integrated 4-scene dry-run runner.
- `native_render_g2_probe --dry-run --suite --verbose`: **4/4 PASS** (0 IOKit calls, 0 GPU submissions).
- `native_render_g2_probe --live --suite` (no ack): exit **3** (0 IOKit calls).
- `tests/test_stage3_3d_fixtures.py` and `tests/test_stage3_phase9_graphics.py` + `tests/test_stage3_graphics_abi_v2.py`: pass on both `build-dbg` and `build` trees (6 dylib exports / 3 system libs, 0 ACO diagnostics, canonical hashes match, existing 4 byte-identical).
- `sh src/nmplugin/build.sh`: 0 new warnings; privacy audit: 0 violations.

---

## 6. Offline Verification Commands

```sh
# G2 core unit suite (ASan+UBSan)
make test-native-render-g2

# G2 probe unit suite + 4-scene dry-run + --live refusal gate (0 GPU submissions)
make test-native-render-g2-probe

# Stage 3 3D fixtures (no Mesa needed; with Mesa runs full dual-tree integration)
make check-stage3-3d-graphics
MESA_DIR=<mesa-min> MESA_BUILD=<mesa-min>/build-dbg nice -n 15 python3 -B tests/test_stage3_3d_fixtures.py
MESA_DIR=<mesa-min> MESA_BUILD=<mesa-min>/build     nice -n 15 python3 -B tests/test_stage3_3d_fixtures.py
```

---

## 7. Roadmap

1. **G2 live hardware acceptance (owner-authorized):** Run `native_render_g2_probe --live --suite --i-understand-live-gpu` on Phoenix (`gfx1103`) under explicit owner approval and compare readback pixels against the software golden rasterizer across all 3 render scenes; verify 0 fault sysctl drift and 0 BO leaks. Item 161 did **not** submit any GPU work.
2. **G2 Metal Render-Pass Shadow Classification & Opt-In Dispatch:** Wire `nvmtl_g2_classify_pass()` into the read-only shadow profiler for 3D Metal apps (Depth+MRT passes), then gate native G2 execution behind an explicit opt-in flag (`NVMTL_NATIVE_RENDER_G2=<exact_process>`) with automatic RADV fallback on any rejected feature.
3. **Broader 3D Shader Coverage:** Add MVP UBO transform, textures, stencil, and >2 MRT fixture coverage after live G2 acceptance.
