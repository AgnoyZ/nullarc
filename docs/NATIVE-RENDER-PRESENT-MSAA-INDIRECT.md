# Native Render P7-3 — IOSurface Present Handoff, Extended CB Formats, 4x MSAA Resolve & Instanced/Indirect Draw PM4 (Item 185)

**Status:** Offline-complete. The two self-contained pure-C11 extension modules (`nvmtl_native_present_iosurface.{h,c}` and `nvmtl_pm4_gfx11_render_ext.{h,c}`) provide the three missing GFX11 Native Render building blocks needed to graduate Native Render beyond 1x RGBA8 offscreen probes:

1. **IOSurface / `CAMetalLayer` Present Handoff** (`nvmtl_native_present_iosurface.{h,c}`): SurfaceShare / ZeroCopy ABI descriptor validation, GFX11 post-render Present flush epilogue with GL2 writeback for DCN 3.1.4 scanout coherence and separate 64-bit EOP completion witness, strict epilogue validator, and fail-closed handoff state machine.
2. **Extended CB Format Table & 4x MSAA + Resolve PM4** (`nvmtl_pm4_gfx11_render_ext.{h,c}`): 12 GFX11 `CB_COLOR_INFO` / `SX_PS_DOWNCONVERT` / `SX_BLEND_OPT_EPSILON` render-target format mappings (including `RGBA16Float`, `RGB10A2Unorm`, `BGR10A2Unorm`, and single/dual-channel targets), 4x MSAA state + clean 1x cold-state restore, `D32F` `SW_MODE=24` color/depth sample-count parity checks, and 4x -> 1x fullscreen resolve emission and validation.
3. **Instanced & Indirect Draw PM4** (`nvmtl_pm4_gfx11_render_ext.{h,c}`): `PKT3_NUM_INSTANCES` (zero-instance no-op), `baseVertex` / `baseInstance` (`GE_INDX_OFFSET` + `VGT_INSTANCE_BASE_ID` + NGG-VS `SPI_SHADER_USER_DATA_GS_0` SGPR pair preserving `s[0:1]` `ring_offsets`), and `PKT3_SET_BASE` + `PKT3_DRAW_INDIRECT` / `PKT3_DRAW_INDEX_INDIRECT` with `VGT_INDEX_TYPE` (`SET_UCONFIG_REG_INDEX idx=2`), `INDEX_BASE`, and `INDEX_BUFFER_SIZE`.

Both modules are pure C11 with zero Objective-C, Metal, Vulkan, Mesa, or IOKit runtime dependencies. All verification is strictly offline under ASan+UBSan with **zero live GPU submissions, zero live system mutations, and `kKextBuild=36` untouched**.

---

## 1. Deliverables & File Scope

| File | Purpose |
| --- | --- |
| `src/nmplugin/nvmtl_native_present_iosurface.h` | Pure-C11 Present handoff public API: ABI constants aligned with `nvmtl_surf_share.{h,c}` and `nvrm_surfshare_abi.h`, descriptor/format types, rejection bitmask & counters, Present epilogue emitter/validator, and handoff state machine (`IDLE -> ACQUIRED -> RENDERING -> FLUSHED -> PRESENTED -> RETIRED`). |
| `src/nmplugin/nvmtl_native_present_iosurface.c` | Descriptor validator, 28-dw color / 26-dw depth GFX11 Present flush epilogue builder with atomic overflow rollback, strict packet-level epilogue validator, and state-machine tracker with fail-closed rejection accounting. |
| `src/nmplugin/nvmtl_pm4_gfx11_render_ext.h` | Pure-C11 GFX11 render extension public API: 12-format CB table, extended CB0 encoder/emitter, 4x MSAA + 1x cold-state restore + D32F `SW_MODE=24` depth parity, 4x -> 1x resolve validator/emitter, instanced/indirect draw emitters, and packet-level IB validators (`validate_draw_ib`, `validate_msaa_ib`, `validate_resolve_ib`, `validate_indirect_ib`). |
| `src/nmplugin/nvmtl_pm4_gfx11_render_ext.c` | Implementation of all format tables, MSAA/resolve emitters, indirect/instanced PM4 encoders, and the full GFX11 packet-level validator walker enforcing GFX11 invariants. |
| `tests/test_native_render_ext.c` | Pure-C11 ASan+UBSan regression suite (**891 assertions**, 0 GPU submissions, synthetic MIT test fixtures). |
| `Makefile` | Adds `check-native-render-ext-compile` and `test-native-render-ext` targets. |
| `src/nmplugin/build.sh` | Compiles and links `nvmtl_pm4_gfx11_render_ext.c` and `nvmtl_native_present_iosurface.c` into the local driver bundle build. |
| `docs/NATIVE-RENDER-PRESENT-MSAA-INDIRECT.md` | This document. |

Existing runtime files (`NVMTLObjects.m`, `nvmtl_vk.c`, `nvmtl_pm4_gfx11_render.*`, `nvmtl_native_render_g1_runtime.*`, `nvmtl_native_render_g2_runtime.*`, `nvmtl_native_render_shadow_diff.*`, `nvmtl_native_compute*`, `src/vcn/*`, `tools/stage3_air_nir_poc/*`) are intentionally untouched for clean parallel-branch isolation.

---

## 2. Module 1: IOSurface / `CAMetalLayer` Native Present Handoff

### 2.1 SurfaceShare / ZeroCopy ABI Alignment

Descriptor validation aligns with `src/nmplugin/nvmtl_surf_share.{h,c}` and `src/phxaccel/nvrm_surfshare_abi.h`:

| `nvmtl_present_format` | bpp | IOSurface FourCC | SurfaceShare `format` | Present Eligible |
| --- | --- | --- | --- | --- |
| `BGRA8_UNORM` | 4 | `'BGRA'` (`0x42475241`) | `1` (`BGRA8`) | Yes |
| `BGRA8_UNORM_SRGB` | 4 | `'BGRA'` (`0x42475241`) | `1` (`BGRA8`) | Yes |
| `RGBA16_FLOAT` | 8 | `'RGhA'` (`0x52476841`) | `0` (direct-only; no dedicated SurfaceShare code) | Yes |
| `BGR10A2_UNORM` | 4 | `'l10r'` (`0x6C313072`) | `3` (`RGB10A2`) | Yes |
| `P010` / other | — | — | `2` / other | Rejected fail-closed (`UNSUPPORTED_FORMAT`) |

Geometry and addressing invariants enforced by `nvmtl_present_validate_desc()`:
- `width`, `height` in `[1, 16384]`.
- `bytes_per_row > 0`, 256-byte GFX11 aligned (`bytes_per_row % 256 == 0`), multiple of `bpp`, `bytes_per_row >= width * bpp`, and `bytes_per_row / bpp <= 16384`.
- `gpu_va != 0`, 256-byte aligned, canonical 48-bit GFX11 VA (`(va >> 47)` all-0 or all-1).
- `length >= (uint64_t)bytes_per_row * height`.
- `surface_id != 0`, `share_cookie != 0`, `plane == 0`, `tiling == NVMTL_PRESENT_TILING_LINEAR` (displayable scanout tiling only; tiled/opaque rejected).
- When `fourcc != 0` or `share_format != 0`, exact match against the selected format entry is required.

### 2.2 GFX11 Present Flush Epilogue (DCN 3.1.4 Scanout Coherence + Invariant #4)

`nvmtl_present_emit_flush_epilogue()` emits an exact, rollback-safe post-render Present epilogue:
- **Color-only (`depth_active == 0`)**: **5 packets / 28 dwords**
- **Color+Depth (`depth_active == 1`)**: **4 packets / 26 dwords**

Packet sequence:
1. `PKT3_EVENT_WRITE` (`VGT_FLUSH`, event `36`, `event_index=4`, 2 dw).
2. `PKT3_EVENT_WRITE` (`FLUSH_AND_INV_CB_META`, event `46`, `event_index=4`, 2 dw) — color-only path (`depth_active == 0`).
3. `PKT3_RELEASE_MEM` (8 dw, **PWS CB/DB flush**):
   - `w1 = 0x8070F52D` (color: `FLUSH_AND_INV_CB_DATA_TS`) or `0x8070F514` (depth: `CACHE_FLUSH_AND_INV_TS`) — `EVENT_INDEX=5`, `GLM_WB|GLM_INV|GLV_INV|GL1_INV|GL2_INV|GL2_WB|SEQ_FORWARD|PWS_ENABLE=1`.
   - `w2..w7 = 0` (GFX11 Invariant #4: PWS release never carries a fence payload; `DATA_SEL=0`, `DST_SEL=0`).
4. `PKT3_ACQUIRE_MEM` (8 dw, **PWS wait + GL2 writeback for DCN 3.1.4 coherence**):
   - `w1 = 0x00022800` (`PWS_STAGE_SEL=CP_ME`, `PWS_COUNTER_SEL=TS_SELECT`, `PWS_ENA2=1`, `PWS_ENA=1`), `w2 = 0xFFFFFFFF`, `w3 = 0x01FFFFFF`, `w4 = 0`, `w5 = 0`, `w6 = 0x80000000` (`PWS_USE_SHADER_COUNTER`), `w7 = 0x00018000` (`GCR_CNTL: GL2_WB | SEQ_FORWARD`).
5. `PKT3_RELEASE_MEM` (8 dw, **separate 64-bit EOP completion witness**):
   - `w1 = 0x00000528` (`BOTTOM_OF_PIPE_TS`, `EVENT_INDEX=5`, `PWS_ENABLE=0`).
   - `w2 = 0x40000000` (`DATA_SEL=2` 64-bit immediate, `DST_SEL=0`).
   - `w3/w4` = 8-byte aligned canonical 48-bit `fence_va`, `w5/w6` = non-zero 64-bit `fence_seq`, `w7 = 0`.

`nvmtl_present_validate_epilogue()` checks every opcode, count, event word, PWS/fence split (rejecting combined PWS+fence packets), `GCR_CNTL` GL2 writeback word, VA alignment/canonicality, non-zero fence sequence, and exact length.

### 2.3 Present Handoff State Machine & Fail-Closed Counters

```text
IDLE --acquire--> ACQUIRED --begin_render--> RENDERING --flush_epilogue--> FLUSHED --present--> PRESENTED --retire--> RETIRED
                     ^                                                                                                   |
                     +----------------------------------------- acquire (next frame) ------------------------------------+
```

- Double-present (`PRESENTED -> present`) increments `stats.double_present` and fails closed with `NVMTL_PRESENT_ERR_STATE`.
- Out-of-order transitions (`acquire` while active, `render` before `acquire`, `flush` before `render`, `present` before `flush`, `retire` before `present`) increment `stats.out_of_order` and leave state intact.
- Accounting invariant verified on every path: `stats.accepted + stats.rejected == stats.total_checks`.

---

## 3. Module 2: Extended CB Formats, 4x MSAA + Resolve & Instanced/Indirect Draw PM4

### 3.1 Extended GFX11 CB Format Table

Verified against GFX11 `CB_COLOR_INFO` (`FORMAT[6:2]`, `NUMBER_TYPE[10:8]`, `COMP_SWAP[12:11]`, `SOURCE_FORMAT[15]`, `LINEAR_GENERAL[17]`, `BLEND_CLAMP[18]`):

| Format | bpp | `CB_COLOR0_INFO` | `SX_PS_DOWNCONVERT` | `SX_BLEND_OPT_EPSILON` | `FORCE_DST_ALPHA_1` |
| --- | --- | --- | --- | --- | --- |
| `BGRA8_UNORM` | 4 | `0x0002880A` | `5` (`32_8_8_8_8`) | `6` (`8BIT`) | 0 |
| `BGRA8_UNORM_SRGB` | 4 | `0x00028E0A` | `5` (`32_8_8_8_8`) | `6` (`8BIT`) | 0 |
| `RGBA8_UNORM` | 4 | `0x0002800A` | `5` (`32_8_8_8_8`) | `6` (`8BIT`) | 0 |
| `RGBA8_UNORM_SRGB` | 4 | `0x0002860A` | `5` (`32_8_8_8_8`) | `6` (`8BIT`) | 0 |
| `RGBA16_FLOAT` | 8 | `0x0006070C` | `0` (`NONE`) | `0` (`EXACT`) | 0 |
| `RGB10A2_UNORM` | 4 | `0x00028009` | `6` (`32_2_10_10_10`) | `7` (`10BIT`) | 0 |
| `BGR10A2_UNORM` | 4 | `0x00028809` | `6` (`32_2_10_10_10`) | `7` (`10BIT`) | 0 |
| `R8_UNORM` | 1 | `0x00028001` | `1` (`32_R`) | `6` (`8BIT`) | 1 |
| `RG8_UNORM` | 2 | `0x00028003` | `2` (`32_GR`) | `6` (`8BIT`) | 1 |
| `R16_FLOAT` | 2 | `0x00060702` | `0` (`NONE`) | `0` (`EXACT`) | 1 |
| `R32_FLOAT` | 4 | `0x00060704` | `0` (`NONE`) | `0` (`EXACT`) | 1 |
| `RG32_FLOAT` | 8 | `0x0006070B` | `0` (`NONE`) | `0` (`EXACT`) | 1 |

Unsupported/compressed formats (BC1..BC7, ETC2, ASTC, depth-as-CB, unknown enum values) fail closed with `NVMTL_GFX11_EXT_ERR_FORMAT`. `nvmtl_gfx11_ext_emit_cb0()` emits 44 dwords matching the `nvmtl_gfx11_emit_cb0` packet layout (`SW_LINEAR` 2D `ATTRIB3 = 0x01000001`, DCC disabled, 256-byte pitch/VA alignment).

### 3.2 4x MSAA State, 1x Cold-State Restore & `D32F` `SW_MODE=24` Parity

Exact GFX11 MSAA context register programming:

| Register | 1x Cold-State Restore | 4x MSAA |
| --- | --- | --- |
| `PA_SC_AA_CONFIG` (`0x28BE0`) | `0x00000000` | `0x2020C002` (`MSAA_NUM_SAMPLES=2`, `AA_MASK_CENTROID_DTMN=1`, `MAX_SAMPLE_DIST=6`, `MSAA_EXPOSED_SAMPLES=2`, `DETAIL_TO_EXPOSED_MODE=2`) |
| `PA_SC_MODE_CNTL_0` (`0x28A48`) | `0x00000022` | `0x00000023` (`MSAA_ENABLE=1`) |
| `PA_SC_CENTROID_PRIORITY_{0,1}` (`0x28BD4..8`) | `0x00000000` | `0x32103210` |
| `PA_SC_AA_SAMPLE_LOCS_PIXEL_*_0` (`0x28BF8/C08/C18/C28`) | `0x00000000` | `0x622AE6AE` (D3D/Metal 4x standard: `(-2,-6)`, `(6,-2)`, `(-6,2)`, `(2,6)`) |
| `PA_SC_AA_MASK_*` (`0x28C38..C`) | `0xFFFFFFFF` | `0xFFFFFFFF` |
| `DB_EQAA` (`0x28804`) | `0x00130000` | `0x00132202` |
| `DB_ALPHA_TO_MASK` (`0x28B70`) | `0x00000000` | `0x00018700` |
| `CB_COLOR0_ATTRIB` (`0x28C74`) | `0` (`\| 4` if `FORCE_DST_ALPHA_1`) | `2` (`NUM_FRAGMENTS=2`, `\| 4` if `FORCE_DST_ALPHA_1`) |
| `CB_COLOR0_ATTRIB3` (`0x28EE0`) | `0x01000001` | `0x01000001` |
| `DB_Z_INFO` (`0x28040`, null DS) | `0x00000000` | `0x00000008` (`NUM_SAMPLES=2`) |
| `DB_Z_INFO` (`0x28040`, `D32F` `SW_MODE=24`) | `0x00100183` | `0x0010018B` (`Z_32_FLOAT \| NUM_SAMPLES=2 \| SW_MODE=24 \| ITERATE_256`) |
| `DB_STENCIL_INFO` (`0x28044`) | `0x00000000` | `0x00000000` |

- `nvmtl_gfx11_ext_emit_msaa_state()` emits **42 dwords** (color-only) or **79 dwords** (with active `D32F` `SW_MODE=24` depth surface, 64 KiB aligned).
- `nvmtl_gfx11_ext_emit_msaa_restore_1x()` emits **42 dwords** unconditionally resetting every AA/EQAA/sample-loc/centroid/CB/null-DS register so subsequent 1x passes never inherit stale 4x sample locations or `DB_Z_INFO.NUM_SAMPLES`.
- Color/depth sample-count mismatches fail closed with `NVMTL_GFX11_EXT_ERR_MSAA`; invalid `SW_MODE != 24`, dimension mismatch, or misaligned/non-canonical depth VA fail closed with `NVMTL_GFX11_EXT_ERR_DEPTH`.

### 3.3 4x -> 1x MSAA Resolve Sequence

`nvmtl_gfx11_ext_validate_resolve()` requires:
- Source `sample_count == 4`, destination `sample_count == 1`.
- Matching `width`, `height`, and supported CB `format`.
- Minimum linear span checks (`src_span_bytes >= pitch * height * 4`, `dst_span_bytes >= pitch * height`) and non-aliasing half-open VA ranges (`[src_va, src_va + src_span)` disjoint from `[dst_va, dst_va + dst_span)` with no 64-bit carry or canonical boundary crossing).

`nvmtl_gfx11_ext_emit_resolve()` emits **139 dwords**:
1. Clean 1x cold-state restore (42 dw).
2. Destination 1x CB0 setup (44 dw).
3. Fullscreen viewport/scissor for `dst` dimensions (24 dw).
4. `VGT_PRIMITIVE_TYPE=TRILIST` (`SET_UCONFIG_REG_INDEX idx=1`) + `VGT_GS_OUT_PRIM_TYPE=TRISTRIP` (6 dw).
5. `PKT3_NUM_INSTANCES(1)` + `PKT3_DRAW_INDEX_AUTO(3, DI_SRC_SEL_AUTO_INDEX)` (5 dw) — caller binds the NGG-VS and 4x sampling resolve PS outside this pass slice.
6. Post-draw CB/GL2 PWS flush via `nvmtl_gfx11_emit_cb_flush()` (18 dw).

`nvmtl_gfx11_ext_validate_resolve_ib()` verifies exact 1x restore completeness (`restore_mask == 0x7FFF`), 1x dst CB0, 3-vertex fullscreen draw, post-draw flush, and optional bit-exact comparison against an expected `nvmtl_gfx11_ext_resolve_desc`.

### 3.4 Instanced & Indirect Draw PM4

- **`PKT3_NUM_INSTANCES` (`0x2F`)**: `nvmtl_gfx11_ext_emit_num_instances()` treats `instance_count == 0` as a clean 0-dw no-op (never silently rewriting `0 -> 1`). Validators reject any emitted `NUM_INSTANCES(0)` packet.
- **`baseVertex` / `baseInstance` (`nvmtl_gfx11_ext_emit_draw_offsets`, 10 dw)**:
  - `SET_UCONFIG_REG` `GE_INDX_OFFSET` (`0x30928`) = `base_vertex`.
  - `SET_UCONFIG_REG` `VGT_INSTANCE_BASE_ID` (`0x30968`) = `base_instance`.
  - `SET_SH_REG` sequence at `SPI_SHADER_USER_DATA_GS_0 + slot * 4` (`0xB230 + slot * 4`, `slot` in `[0, 14]`, raw SH index `0x8C + slot`) writing `[base_vertex, base_instance]`.
  - Strictly preserves the GFX11 NGG-VS 16-SGPR user-data budget (`USER_DATA_GS_0 == s8` after `s[0:1]` `ring_offsets`) and forbids legacy HW VS SH registers (`0xB100..0xB1FF`).
- **`PKT3_SET_BASE` (`0x7B`) + `PKT3_DRAW_INDIRECT` (`0x24`) / `PKT3_DRAW_INDEX_INDIRECT` (`0x25`)**:
  - `SET_BASE` (`base_index = 1`, matching RADV/RadeonSI `BASE_INDEX_DRAW_INDIRECT`; 8-byte aligned base address with any 4-byte input residual folded into each draw's `data_offset`).
  - Non-indexed (`index_type == NONE`): `stride_bytes >= 16` (4B aligned), 16-byte draw record, `DRAW_INDIRECT` initiator `DI_SRC_SEL_AUTO_INDEX (2)`.
  - Indexed (`UINT16` / `UINT32`; `UINT8` rejected fail-closed): `stride_bytes >= 20` (4B aligned), 20-byte draw record, emits `VGT_INDEX_TYPE` (`0x3090C`) via `SET_UCONFIG_REG_INDEX idx=2` (`0x20000243`), `PKT3_INDEX_BASE` (`0x26`, 2B/4B aligned canonical VA), `PKT3_INDEX_BUFFER_SIZE` (`0x13`, index count), and `DRAW_INDEX_INDIRECT` initiator `DI_SRC_SEL_DMA (0)`.
  - Up to `NVMTL_EXT_MAX_INDIRECT_DRAWS` (64) draws per call with strict 64-bit buffer bounds, canonical VA, and 32-bit `data_offset` overflow checks.
  - Full-pipeline validator `nvmtl_gfx11_ext_validate_draw_ib()` enforces preamble, NGG-VS/PS completeness, CB0 validity, MSAA/depth parity, contiguous `USER_DATA_GS` SGPR pair (`inst_loc == vtx_loc + 1`), post-draw PWS flush, separate 64-bit EOP fence (Invariant #4), and rejects legacy VS, compute SH registers (`>= 0xB800`), `DISPATCH_DIRECT`, and `PKT3_DRAW_INDEX_2` size/alignment errors.

---

## 4. Offline Verification

All builds and tests run strictly offline (`nice -n 15`, `-j2`, zero GPU submissions):

```sh
# 1. Pure-C11 ASan + UBSan unit & integration suite (891 assertions)
nice -n 15 make -j2 test-native-render-ext

# 2. Strict -std=c11 -Wall -Wextra -Werror syntax check on the new TUs + test
nice -n 15 make check-native-render-ext-compile

# 3. Full nmplugin compile & local bundle link check
nice -n 15 make -j2 check-nmplugin-compile
nice -n 15 ./src/nmplugin/build.sh

# 4. Privacy / IP audit (must report 0 violations)
nice -n 15 python3 .github/scripts/privacy_audit.py
```

Offline validation covers PM4 encoding, register bitfields, descriptor/bounds/aliasing validation, tamper-rejection matrices, and sanitizer cleanliness. It does **not** constitute live hardware GPU/DCN scanout acceptance; live hardware testing requires explicit owner authorization on target hardware.
