# Native Render G0 Prototype — Standalone GFX11 `IP_GFX` Offscreen PM4 Renderer

Status: **Stage G0B live probe preparation complete** (offline compile/unit-tested; 0 live system
mutations, 0 GPU submissions executed during offline prep). Live `--live --i-understand-live-gpu`
execution on the Radeon 780M is ready for the separate owner-approved hardware acceptance wave.

Base: `origin/main` (`082bfb13`). Executes Stage G0A (Item 116) + Stage G0B prep (Item 118) from
`docs/WINDOWSERVER-NATIVE-RENDER-AUDIT.md` without modifying any kernel code (`kKextBuild` remains
`36`, where `PhxBringup` already adopts the GFX ring and exposes `PHX_AMDGPU_HW_IP_GFX` on selector
7) and with zero file overlap against parallel compute/VCN/AIR branches.

---

## 1. Deliverables & Architecture

| File | Role | Dependencies |
| --- | --- | --- |
| `src/nmplugin/nvmtl_pm4_gfx11_render.h` | Pure-C11 GFX11 `IP_GFX` render PM4 register map, bitfields, public API | `<stdint.h>`, `<stddef.h>` only |
| `src/nmplugin/nvmtl_pm4_gfx11_render.c` | Preamble, viewport/scissor, CB0 `SW_LINEAR`, NGG-VS, PS, `DRAW_INDEX_AUTO`, PWS CB+GL2 flush encoder, reference ACO Wave32 ISA blobs, fail-closed CP packet walker | `<string.h>` only |
| `tools/native_render_g0_probe.c` | Standalone offscreen probe (`--dry-run` default: 0 IOKit calls; Stage G0B `--live --i-understand-live-gpu` `IP_GFX` submit + pixel/padding readback + `--suite` 4-case matrix) | `nvmtl_pm4_gfx11_render.{h,c}`, `nvmtl_pm4_phxn_c.{h,c}`, `IOKit`/`CoreFoundation` (live path only) |
| `tests/test_native_render_g0.c` | ASan+UBSan unit test suite (293 assertions: Mesa register pins, format/blend/resolution matrix, negative fail-closed encoder & CP-walk tests, BGRA8/RGBA8 packing, blend math, row-padding OOB & pixel mismatch detection) | `nvmtl_pm4_gfx11_render.{h,c}`, pure-C helpers from `tools/native_render_g0_probe.c` |
| `Makefile` | Standalone `check-native-render-g0-compile`, `native-render-g0-probe-build`, and `test-native-render-g0` targets | Offline C11 compiler + macOS `IOKit`/`CoreFoundation` for probe link |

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

- **G0A (merged in PR #72):** Proves the pure-C GFX11 `IP_GFX` graphics PM4 stream, NGG-VS + PS ABI,
  `SW_LINEAR` CB0 encoding, RB+ blend presets, PWS CB+GL2 flush, and fail-closed CP packet-walk
  validator offline.
- **G0B (this PR — probe prep ready for authorized live smoke):** Implements the complete gated
  `--live --i-understand-live-gpu` path in `tools/native_render_g0_probe.c` over `nvmtl_pm4_phxn_c`
  (`PHX_AMDGPU_HW_IP_GFX = 0`, selector 7 submit, selector 8 wait, pre/post health checks, full
  pixel + row-padding readback, and 4-case `--suite` matrix).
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

## 5. Stage G0B Kernel Contract Audit (`nvmtl_pm4_phxn_c` & `PhxNativeClient`)

Audited `src/nmplugin/nvmtl_pm4_phxn_c.{h,c}`, `src/phxbringup/v2/PhxNativeClient.cpp`,
`src/phxbringup/core/sched/submit.cpp`, `src/phxbringup/core/sched/ring.cpp`, and
`src/phxbringup/v2/PhxV2Tables.h` read-only — **no transport or kernel changes required**:

1. **Selector 7 (`PHXN_SEL_SUBMIT`) with `NVMTL_PM4_IP_GFX` (`0`):**
   - `nvmtl_phxn_c_submit(..., NVMTL_PM4_IP_GFX, &seqno)` zero-initializes `phxn_cs_ib` (so
     `ip_instance = 0`, `ring = 0`, `_pad = 0`, `flags = 0`) and sets
     `req.ib.ip_type = (uint32_t)NVMTL_PM4_IP_GFX` (`0 == PHX_AMDGPU_HW_IP_GFX`).
   - `IOAccelPhxNativeClient::doSubmit()` (`PhxNativeClient.cpp:468-515`) accepts both
     `PHX_AMDGPU_HW_IP_GFX (0)` and `PHX_AMDGPU_HW_IP_COMPUTE (1)` with `ip_instance == 0` and
     `ring == 0`, checks `table_.ibCovered()`, sets `gfx = (ib.ip_type == PHX_AMDGPU_HW_IP_GFX)`,
     and dispatches `Scheduler::submit(vmid_, gfx, ...)`.
   - `Scheduler::submit()` (`submit.cpp:69,113-138`) routes `gfx == true` to GFX ring `q[1]`,
     omits the MEC-only compute prefix, emits `PKT3_INDIRECT_BUFFER` without `kIbValid` (compute
     only), allocates a monotonic global sequence `seq = ++gNext`, and appends the queue's EOP
     `RELEASE_MEM` fence write (`kFenceGcr = 0x06603514`, GL2 WB + GLM WB/INV).
2. **Selector 8 (`PHXN_SEL_WAITSEQ`) contract:**
   - `WAITSEQ` takes `{ seqno, timeout_ns, 0 }` (no `ip_type` field) and waits on the **global**
     retired watermark `Scheduler::retired()` (`ring.cpp:132-162`), which inspects **both**
     `q[0]` (Compute) and `q[1]` (GFX) fences and computes the minimum unfinished sequence across
     all active queues minus one.
   - `nvmtl_phxn_c_wait_seq()` checks `out[0] == 0 && out[1] >= seqno`, which works identically
     for `IP_GFX` and `IP_COMPUTE` with zero hardcoding of `IP_COMPUTE`.
   - When `retired >= target`, `doWaitSeq()` also calls `flushBos()` before returning to userspace.
3. **BO allocation domain & alignment:**
   - `nvmtl_phxn_c_bo_alloc(..., align=4096, domain=PHX_AMDGPU_GEM_DOMAIN_GTT (2), high=0, ...)`
     creates a `PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED` low-window BO, maps it into CPU memory
     via `IOConnectMapMemory64`, and maps it into GPUVM via `PHXN_SEL_GEMVA` with
     `READABLE | WRITEABLE | EXECUTABLE`. Low-window allocations step on 64 KiB boundaries
     (`0x10000`), automatically satisfying GFX11 256-byte ISA and CB0 base alignment.
4. **Live health & build identity contract (PhxBringup v2 build 36):**
   - `kKextBuild == 36` is verified via `PHXN_SEL_QUERYINFO` (`info.kext_build == 36`; note that
     `PhxBringup` exposes `phx-build` in IORegistry and `info.kext_build` via ABI, not a
     `debug.phx_build` sysctl).
   - The 5 live fault counters enforced before and after every submission match the repository's
     proven live probes (`air_nir_live_probe.c`, `native_compute_probe.cpp`, `phx_mtl_audit.m`):
     `debug.phx_pm_errors`, `debug.phx_hang_kills`, `debug.phx_soft_resets`,
     `debug.phx_uma_vram_faults`, and `debug.phxfb_zc_faults` (plus `WindowServer` PID via
     `CTL_KERN/KERN_PROC`).

---

## 6. Stage G0B `--live` Usage & Acceptance Criteria

Build cleanly offline:

```sh
nice -n 15 make -j2 check-native-render-g0-compile native-render-g0-probe-build test-native-render-g0
```

Authorized hardware smoke (ONLY after owner hardware-gate approval):

```sh
# Single 256x256 BGRA8_UNORM opaque smoke (exact 0-LSB match over 0xDEADBEEF sentinel):
./build/native_render_g0_probe --live --i-understand-live-gpu

# Full 4-case fail-fast matrix (BGRA8 opaque, RGBA8 opaque, BGRA8 premul, BGRA8 srcalpha):
./build/native_render_g0_probe --live --i-understand-live-gpu --suite
```

Additional CLI flags:
- `--width N`, `--height N`, `--pitch N`: target geometry (auto-rounds pitch to 256B if omitted)
- `--bgra8` / `--rgba8`: color target format
- `--blend opaque|premul|srcalpha`: CB0 blend preset
- `--color R,G,B,A`: solid foreground RGBA (passed in PS user SGPRs `s0..s3`)
- `--bg R,G,B,A`: pre-filled background RGBA for blend tests (opaque always pre-fills `0xDEADBEEF`)
- `--tol N`: per-channel LSB tolerance (defaults to `0` for `opaque`, `1` for `premul`/`srcalpha`)
- `--no-pad-check`: disable `[width*4..pitch_bytes)` `0xA5` sentinel verification
- `--timeout-ms N`: bounded `WAITSEQ` timeout in ms (default `2000`, max `10000`)

**Stage G0B Acceptance Criteria:**
1. Pre-flight confirms `kext_build == 36`, `WindowServer` alive, and all 5 fault sysctls `== 0`.
2. All 4 `--suite` cases retire cleanly on `IP_GFX` well within `--timeout-ms 2000`.
3. `bgra8-opaque` and `rgba8-opaque` match **100% byte-exact** (`tol=0`, 65,536 / 65,536 pixels,
   zero `0xDEADBEEF` sentinel left behind).
4. `bgra8-premul` and `bgra8-srcalpha` match expected blended RGBA over non-zero background within
   `<= 1 LSB` across all 65,536 pixels, and all row-padding sentinels remain untouched.
5. `nvmtl_phxn_c_bo_live_count == 0` before close, `WindowServer` PID unchanged, and all 5 fault
   sysctls remain `0` post-flight.

---

## 7. Offline Verification Evidence

Executed strictly offline with `nice -n 15 make -j2` (0 GPU submissions, 0 live file edits):

```text
$ nice -n 15 make -j2 check-native-render-g0-compile native-render-g0-probe-build test-native-render-g0
check-native-render-g0-compile: OK (4 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)
test_native_render_g0: 293 passed, 0 failed
native_render_g0_probe: DRY-RUN PASS (0 IOKit calls, 0 GPU submissions)
  target: 256x256 pitch=1024B format=BGRA8_UNORM blend=opaque rt_va=0x000100100000
  color:  fg=RGBA(0.250, 0.500, 0.750, 1.000) bg=RGBA(0.250, 0.500, 0.750, 1.000) expect=0xFF4080BF(RGBA=64,128,191,255)
  ngg_vs: va=0x000100010000 ndw=34 exec=116B rsrc1=0x082C0001 rsrc2=0x00000000 rsrc3=0x003FFFFD rsrc4=0x01BF0001
  ps:     va=0x000100010100 ndw=12 exec=28B rsrc1=0x002C0001 rsrc2=0x00000008 rsrc3=0x007F003F rsrc4=0x00020000
  ib:     ndw=435 (1740 bytes) packets=128 ctx_regs=117 sh_regs=33 ucfg_regs=13 draws=1
  checks: context_ctrl=1 cb0=1 ngg_gs=1 ps=1 draw=1 cb_flush=1
test-native-render-g0: OK (ASan+UBSan unit suite + dry-run probe + --live refusal gate, 0 GPU submissions)
```
