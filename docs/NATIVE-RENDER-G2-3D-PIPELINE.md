# Native Render G2: GFX11 3D Graphics Pipeline Prototype (Item 159)

> **Status:** Offline Pure-C11 Foundation & ASan/UBSan Verified (Zero live GPU submissions, zero system mutations).
> **Files:** `src/nmplugin/nvmtl_native_render_g2.h`, `src/nmplugin/nvmtl_native_render_g2.c`, `tests/test_native_render_g2.c`.

## 1. Overview & Motivation

Native Render G0 (`nvmtl_pm4_gfx11_render.{h,c}`), G0.5 (`nvmtl_native_render_g05.{h,c}`), and G1 (`nvmtl_native_render_g1_*.{h,c}`) proved standalone GFX11 (`gfx1103` Phoenix) `IP_GFX` 2D compositing (solid fills, linear textured quads, rounded-rect clip masks, single-RT color blending). **Native Render G2** extends this standalone pure-C11 PM4 stack into **3D graphics rendering** with:

1. **Depth / Stencil (`DB`)** — D32F, D24S8, and D32F+S8 depth-stencil attachments, full compare ops (`NEVER..ALWAYS`), depth write toggle, front/back stencil ops & reference/mask registers, and GFX11 `ITERATE_256=1` compliance.
2. **Vertex Buffer (`V#`) & Index Buffer (`IBO`)** — GFX11 128-bit `SQ_BUF_RSRC_WORD0..3` VBO descriptors, 3D viewport/clip/cull state (`PA_CL_VTE_CNTL`, `PA_CL_CLIP_CNTL`, `PA_SU_SC_MODE_CNTL`), and indexed draws via GFX11 `R_03090C_VGT_INDEX_TYPE` (`SET_UCONFIG_REG_INDEX` idx=2) + `PKT3_DRAW_INDEX_2` (`0x27`) with `base_vertex` (`GE_INDX_OFFSET`) & `instance_count`, alongside non-indexed `PKT3_DRAW_INDEX_AUTO` (`0x2D`).
3. **Multiple Render Targets (`MRT`, `CB_COLOR0..3`)** — Up to 4 simultaneous color targets (`RGBA8_UNORM`, `BGRA8_UNORM`, `RGBA8_SRGB`, `RGBA16_FLOAT`, `RGBA32_FLOAT`), per-RT blend controls (`CB_BLEND0..3_CONTROL` + `SX_MRT0..3_BLEND_OPT`), `CB_TARGET_MASK`/`CB_SHADER_MASK` parity, and explicit disabling of unused CB slots.
4. **GFX11 Cold-State Safety Preamble (PR #113 + Scratch/Attr-Ring)** — Inherits `PA_SC_VRS_OVERRIDE_CNTL=0` + `GE_VRS_RATE=0` (1x1 VRS reset) and 1x MSAA sample-location/centroid-priority reset, adds 48-bit `SPI_ATTRIBUTE_RING_BASE` (`VA[47:16]`, supporting `0xFFFF800000000000 -> 0x80000000`) and `SPI_TMPRING_SIZE` + `SPI_GFX_SCRATCH_BASE_LO/HI`.
5. **Fail-Closed Eligibility Gate, Strict CP Validator, & Software 3D Golden Rasterizer** — Deterministic CPU reference with Z-buffer, stencil test, CW/CCW backface culling, `base_vertex` indexed meshes, and 2-RT MRT output.

---

## 2. Verified GFX11 (`gfx1103`) Register & Packet Reference

Every register offset, bitfield shift, enum value, and PM4 packet layout was cross-checked directly against Mesa's GFX11 headers (`amdgfxregs.h`, `amd_cp_packets_gfx11.h`, `sid.h`, `ac_descriptors.c`, `ac_cmdbuf_cp.c`, `ac_barrier.c`, `radv_cmd_buffer.c`).

### 2.1 Depth / Stencil (`DB`) Context Registers (GFX11 Non-Packed Path)

| Register | Address | GFX11 Encoding / Notes | Mesa Reference |
|---|---|---|---|
| `DB_RENDER_CONTROL` | `0x028000` | `DEPTH_COMPRESS_DISABLE(1)<<6 \| STENCIL_COMPRESS_DISABLE(1)<<5` (HTILE off) | `amdgfxregs.h:9408`, `radv_cmd_buffer.c:5204` |
| `DB_DEPTH_VIEW` | `0x028008` | `SLICE_START[10:0]`, `SLICE_MAX[23:13]`, `Z_READ_ONLY[24]`, `STENCIL_READ_ONLY[25]`, `MIPID_GFX9[29:26]` | `amdgfxregs.h:9514`, `ac_descriptors.c:1024` |
| `DB_RENDER_OVERRIDE` | `0x02800C` | `FORCE_HIZ_ENABLE(FORCE_DISABLE=2)<<0`, `FORCE_HIS_ENABLE0/1(2)` | `amdgfxregs.h:9540` |
| `DB_DEPTH_SIZE_XY` | `0x02801C` | `X_MAX(width-1)[13:0] \| Y_MAX(height-1)[29:16]` (GFX10–11.5; note legacy `0x028058` is `<= gfx81`) | `amdgfxregs.h:9772`, `ac_descriptors.c:1049` |
| `DB_STENCIL_CLEAR` / `DB_DEPTH_CLEAR` | `0x028028` / `0x02802C` | 8-bit clear stencil / float32 clear depth | `amdgfxregs.h:9810-9815` |
| `DB_Z_INFO` | `0x028040` | `FORMAT[1:0]` (`0=INVALID`, `1=Z_16`, `2=Z_24`, `3=Z_32_FLOAT`), `NUM_SAMPLES[3:2]`, `SW_MODE[8:4]`, `MAXMIP[19:16]`, **`ITERATE_256[20]=1`** (mandatory on GFX11) | `amdgfxregs.h:10053`, `ac_descriptors.c:1035` |
| `DB_STENCIL_INFO` | `0x028044` | `FORMAT[0]` (`0=INVALID`, `1=STENCIL_8`), `SW_MODE[8:4]`, **`ITERATE_256[20]=1`**, `TILE_STENCIL_DISABLE[29]=1` | `amdgfxregs.h:10121`, `ac_descriptors.c:1040` |
| `DB_Z_READ_BASE` / `DB_Z_WRITE_BASE` | `0x028048` / `0x028050` | Low 32 bits of `z_va >> 8` (256B aligned) | `amdgfxregs.h:10192-10199`, `radv_cmd_buffer.c:5211` |
| `DB_STENCIL_READ_BASE` / `DB_STENCIL_WRITE_BASE` | `0x02804C` / `0x028054` | Low 32 bits of `stencil_va >> 8` (separate GFX11 stencil plane) | `amdgfxregs.h:10193-10201` |
| `DB_{Z,STENCIL}_{READ,WRITE}_BASE_HI` | `0x028068..0x028074` | `BASE_HI[7:0]` = `(va >> 40) & 0xFF` (plus `DB_HTILE_DATA_BASE_HI` at `0x028078`) | `amdgfxregs.h:10348-10539`, `radv_cmd_buffer.c:5217` |
| `DB_STENCIL_CONTROL` | `0x02842C` | Front `[11:0]` (`FAIL`/`ZPASS`/`ZFAIL`), Back `[23:12]` (`FAIL_BF`/`ZPASS_BF`/`ZFAIL_BF`) | `amdgfxregs.h:11487` |
| `DB_STENCILREFMASK[_BF]` | `0x028430` / `0x028434` | `TESTVAL[7:0] \| MASK[15:8] \| WRITEMASK[23:16] \| OPVAL[31:24]` | `amdgfxregs.h:11523-11550` |
| `DB_DEPTH_CONTROL` | `0x028800` | `STENCIL_EN[0]`, `Z_EN[1]`, `Z_WRITE_EN[2]`, `ZFUNC[6:4]`, `BACKFACE_EN[7]`, `STENCILFUNC[10:8]`, `STENCILFUNC_BF[22:20]` | `amdgfxregs.h:12877` |
| `DB_SHADER_CONTROL` | `0x02880C` | `Z_EXPORT_EN[0]`, `Z_ORDER[5:4]` (`0=LATE_Z`, `1=EARLY_Z_THEN_LATE_Z`), `KILL_EN[6]` | `amdgfxregs.h:13007` |

### 2.2 Vertex Buffer (`V#`), Index Buffer (`IBO`), & 3D Rasterizer Registers

| Register / Packet | Address / Opcode | GFX11 Encoding / Notes | Mesa Reference |
|---|---|---|---|
| `SQ_BUF_RSRC_WORD0..3` (`V#`) | 128-bit descriptor | `W0=va[31:0]`, `W1=va[47:32] \| STRIDE[29:16] \| SWIZZLE_EN_GFX11[31:30]`, `W2=size`, `W3=DST_SEL[11:0] \| FORMAT_GFX10[18:12] \| OOB_SELECT[29:28]` | `amdgfxregs.h:5446-5890`, `ac_descriptors.c:820-885` |
| `PA_CL_CLIP_CNTL` | `0x028810` | `DX_CLIP_SPACE_DEF[19]=1` (`[0,1]` Z), `DX_LINEAR_ATTR_CLIP_ENA[24]=1`, `ZCLIP_{NEAR,FAR}_DISABLE[27:26]` | `amdgfxregs.h:13076` |
| `PA_SU_SC_MODE_CNTL` | `0x028814` | `CULL_FRONT[0]`, `CULL_BACK[1]`, `FACE[2]` (`0=CCW`, `1=CW`), `POLYMODE_{FRONT,BACK}_PTYPE=2` (triangles) | `amdgfxregs.h:13168`, `radv_cmd_buffer.c:13364` |
| `PA_CL_VTE_CNTL` | `0x028818` | `0x0000043F`: X/Y/Z viewport scale & offset enabled + `VTX_W0_FMT(1<<10)` | `amdgfxregs.h:13310` |
| `VGT_INDEX_TYPE` | `0x03090C` (UCONFIG) | Emitted via **`PKT3_SET_UCONFIG_REG_INDEX` (`0x7A`) with `INDEX=2`** (`V_7A1_INDEX_TYPE`); `0=VGT_INDEX_16`, `1=VGT_INDEX_32`. Legacy `PKT3_INDEX_TYPE` (`0x2A`) is GFX6–8 only and rejected on GFX11. | `amdgfxregs.h:17685`, `amd_cp_packets_gfx11.h:1653`, `radv_cmd_buffer.c:7848` |
| `GE_INDX_OFFSET` / `VGT_INSTANCE_BASE_ID` | `0x030928` / `0x030968` | `base_vertex` / `first_instance` | `amdgfxregs.h:17705,17817` |
| `PKT3_DRAW_INDEX_2` | `0x27` (5 payload dw) | `MAX_SIZE`, `INDEX_BASE_LO`, `INDEX_BASE_HI`, `INDEX_COUNT`, `DI_SRC_SEL_DMA(0)` | `amd_cp_packets_gfx11.h:623`, `radv_cmd_buffer.c:11695` |
| `PKT3_DRAW_INDEX_AUTO` | `0x2D` (2 payload dw) | `VERTEX_COUNT`, `DI_SRC_SEL_AUTO_INDEX(2)` | `amd_cp_packets_gfx11.h:630` |

### 2.3 Multiple Render Targets (`MRT`, `CB_COLOR0..3`) & Cold-State Safety Registers

| Register | Address / Stride | GFX11 Encoding / Notes | Mesa Reference |
|---|---|---|---|
| `CB_COLORi_{BASE,VIEW,INFO,ATTRIB,FDCC,DCC_BASE}` | `CB_COLOR0_* + i * 0x3C` | `i = 0..3`; unused slots explicitly zero `CB_COLORi_INFO` | `amdgfxregs.h:15740-16220`, `radv_cmd_buffer.c:4955` |
| `CB_COLORi_{BASE_EXT,DCC_BASE_EXT,ATTRIB2,ATTRIB3}` | `CB_COLOR0_* + i * 0x04` | `BASE_EXT` = `(va >> 40) & 0xFF`; `SW_LINEAR` pitch encoded via `ATTRIB2.MIP0_WIDTH` | `amdgfxregs.h:16323-16485` |
| `CB_TARGET_MASK` / `CB_SHADER_MASK` | `0x028238` / `0x02823C` | 4-bit nibble per RT (`[3:0]`=RT0 .. `[15:12]`=RT3); strict parity enforced by validator | `amdgfxregs.h:10839-10885` |
| `CB_BLEND0..3_CONTROL` / `SX_MRT0..3_BLEND_OPT` | `0x028780+4*i` / `0x028760+4*i` | Independent per-RT blend (`OPAQUE`, `PREMUL_SRCOVER`, `SRC_ALPHA_OVER`, `ADDITIVE`) | `amdgfxregs.h:12698-12804` |
| `SPI_TMPRING_SIZE` + `SPI_GFX_SCRATCH_BASE_{LO,HI}` | `0x0286E8..0x0286F0` | 3 contiguous context regs (`WAVES[11:0] \| WAVESIZE_256B[29:12]`, `va>>8`, `va>>40`) | `amdgfxregs.h:12455-12466`, `ac_cmdbuf_cp.c:388` |
| `SPI_ATTRIBUTE_RING_{BASE,SIZE}` | `0x031118` / `0x03111C` | `BASE = (uint32_t)(va >> 16)` (`VA[47:16]`, so `0xFFFF800000000000 -> 0x80000000`) | `ac_cmdbuf_cp.c:295-310` |
| `PA_SC_VRS_OVERRIDE_CNTL` / `GE_VRS_RATE` | `0x0283D0` / `0x03098C` | Forced to `0` (PASSTHRU 1x1) before first draw (PR #113 cold-state invariant) | `amdgfxregs.h:11265,17903` |
| Post-Pass DB + CB Coherency Flush | `EVENT_WRITE` + `RELEASE_MEM` + `ACQUIRE_MEM` | `VGT_FLUSH` + `CACHE_FLUSH_AND_INV_TS` (`20`) when DB active (GFX11 cannot flush `DB_META` standalone per `ac_barrier.c:131-133`), or `FLUSH_AND_INV_CB_META` + `FLUSH_AND_INV_CB_DATA_TS` (`45`) when color-only, plus optional 64-bit EOP fence | `ac_barrier.c:130-175` |

---

## 3. Fail-Closed Eligibility Matrix (`nvmtl_g2_classify_pass`)

`nvmtl_g2_emit_pass()` runs `nvmtl_g2_classify_pass()` before emitting a single dword. Any non-zero `reject_mask` bit refuses emission atomically (leaving `ib->ndw` unchanged) so callers fall back cleanly to RADV:

| Feature / Precondition | G2 Prototype Status | Reject Bit if Violated |
|---|---|---|
| Single-sample (`sample_count == 1`) | **Supported** | `NVMTL_G2_REJECT_MSAA_UNSUPPORTED` |
| MRT 1..4 color targets (or depth-only pass) | **Supported** | `NVMTL_G2_REJECT_MRT_COUNT` |
| `RGBA8_UNORM`, `BGRA8_UNORM`, `RGBA8_SRGB`, `RGBA16_FLOAT`, `RGBA32_FLOAT` (`SW_LINEAR`, 256B aligned) | **Supported** | `NVMTL_G2_REJECT_COLOR_FORMAT` / `NVMTL_G2_REJECT_COLOR_GEOMETRY` |
| Depth/Stencil `D32F`, `D24S8`, `D32F_S8` (256B aligned Z/S planes, `SW_LINEAR` or `SW_64KB_Z_X`) | **Supported** | `NVMTL_G2_REJECT_DEPTH_FORMAT` / `NVMTL_G2_REJECT_DEPTH_GEOMETRY` / `NVMTL_G2_REJECT_DEPTH_STATE` |
| Wave32 NGG-VS + Wave32 PS (`isa_va` 256B aligned, valid `spi_ps_input_ena/addr`, MRT col format & mask) | **Supported** | `NVMTL_G2_REJECT_SHADER_META` |
| Up to 8 VBO `V#` descriptors + `UINT16`/`UINT32` IBO (`PKT3_DRAW_INDEX_2`) or non-indexed (`DRAW_INDEX_AUTO`) | **Supported** | `NVMTL_G2_REJECT_VBO_DESC` / `NVMTL_G2_REJECT_IBO_DESC` |
| High-window 64 KiB aligned `SPI_ATTRIBUTE_RING` when `vs_param_exports > 0` | **Supported** | `NVMTL_G2_REJECT_ATTR_RING` |
| Graphics scratch (`SPI_TMPRING_SIZE` + `SPI_GFX_SCRATCH_BASE`) when `SCRATCH_EN=1` | **Supported** | `NVMTL_G2_REJECT_SCRATCH` |
| Tessellation / Geometry / Mesh / Task shaders | **Rejected (fail-closed -> RADV)** | `NVMTL_G2_REJECT_UNSUPPORTED_STAGE` |

---

## 4. Offline Verification Summary

Built and executed standalone with strict C11 warnings and sanitizers:

```sh
clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -Isrc/nmplugin src/nmplugin/nvmtl_pm4_gfx11_render.c src/nmplugin/nvmtl_native_render_g2.c \
  tests/test_native_render_g2.c -lm -o /tmp/test_native_render_g2 && /tmp/test_native_render_g2
```

Coverage in `tests/test_native_render_g2.c` (87 assertions, 0 failures, 0 warnings, 0 ASan/UBSan findings):
- **3D Z-buffer occlusion:** near vs. far overlapping triangles under `LESS`, `GREATER` (reverse-Z), and `depth_write=OFF` verifying exact pixels and depth values.
- **Indexed 3D meshes:** `UINT16` and `UINT32` `R_03090C_VGT_INDEX_TYPE` + `PKT3_DRAW_INDEX_2` + `GE_INDX_OFFSET` (`base_vertex`), plus bit-exact software `UINT16`/`UINT32` parity.
- **Backface culling:** `PA_SU_SC_MODE_CNTL` CW/CCW + FRONT/BACK bit checks and all 4 software winding/cull combinations.
- **MRT 2-RT & 4-RT:** `CB_COLOR0..3` emission, `CB_TARGET_MASK`/`CB_SHADER_MASK` (`0xFF` / `0xFFFF`), 4 distinct per-RT `CB_BLEND0..3_CONTROL` configs, and software 2-RT opaque+additive output.
- **Cold-state safety:** PR #113 1x1 VRS & sample-loc reset, `0xFFFF800000000000` high-VA `SPI_ATTRIBUTE_RING_BASE == 0x80000000`, `SPI_TMPRING_SIZE` + `SPI_GFX_SCRATCH_BASE_LO/HI`, and VBO `V#` descriptor encoding.
- **Stencil test & ops:** D24S8 `DB_STENCIL_CONTROL` / `DB_STENCILREFMASK` PM4 checks and two-pass software stencil mask verification.
- **Fail-closed rejections & IB corruption detection:** MSAA=4, MRT=5, unsupported depth format, null VAs, mesh shader, corrupted VRS override, zeroed attribute-ring base, stripped `VGT_INDEX_TYPE`, CB mask mismatch, invalid `DB_Z_INFO`, truncated EOP tail, and atomic overflow rollback.

---

## 5. Roadmap to Live G2 Probe & Metal 3D Pipeline Integration

1. **G2a Offline ACO Shader Fixtures:** Compile Wave32 GFX11 NGG-VS (reading 128-bit `V#` position+color+normal via `buffer_load_format_xyzw`, multiplying MVP from split VS UBO BDA, writing 2 varyings to attribute ring) and 2-RT MRT Wave32 PS via Stage 3 AIR->NIR->ACO.
2. **G2b Authorized Hardware Offscreen Probe (`phxctl` / `nvmtl_g2_probe`):** Submit a single offscreen rotating/overlapping 3D indexed cube + Z-buffer + 2-RT MRT pass on Phoenix (`gfx1103`) under explicit owner authorization and compare readback pixels bit-for-bit against `nvmtl_g2_sw_render_scene()`.
3. **G2c Metal Render-Pass Shadow Classification & Opt-In Dispatch:** Wire `nvmtl_g2_classify_pass()` into the read-only shadow profiler for 3D Metal apps (Depth+MRT passes), then gate native G2 execution behind an explicit opt-in flag (`NVMTL_NATIVE_RENDER_G2=<exact_process>`) with automatic RADV fallback on any rejected feature.
