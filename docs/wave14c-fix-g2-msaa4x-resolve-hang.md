# Wave 14C Fix #1 (Item 254) — Offline root cause & fix for the 780M native G2 4x MSAA resolve (`msaa4x_resolve`) hang

Status: **offline root-cause audit and fix only.** Zero live GPU submissions, zero `sudo`, zero
system/kext/AuxKC/EFI/NVRAM/`nvrm610.conf` mutation. `kKextBuild` remains **36**
(`src/phxbringup/v2/PhxV2Tables.h` untouched) and `libnullarc_air_nir.dylib` is unchanged.

---

## 1. Incident evidence (Wave 14B Stage S2-3b)

Live Gate S2-3b ran the G2 opt-in + AIR→NIR probe on the AMD Radeon 780M (gfx1103, Phoenix) with
`NVMTL_RENDER_BACKEND=native NVMTL_RENDER_G2=1 NVMTL_RENDER_G2_AIR_NIR=1 NVMTL_RENDER_SHADOW_DIFF=1`.
The first 8 scenes passed `4096/4096` bit-exact (including `failclosed_d16_depth` running natively on
Depth16). Scene #9 (`msaa4x_resolve`, newly unblocked by Wave 14B PR #199) wedged the GFX ring:

- `scene msaa4x_resolve: FAIL error=command_buffer_status_5 detail=device unavailable: completion witness missing; first failure retained elapsed_ms=10505.381 gpu_calls=1`
- `vk: slowest submit so far 7465 ms (budget 60000 ms)` / `vk: keep witness 16 NOT seen after 1000 ms (slot holds 0)`
- `debug.phx_hang_kills` `0 -> 3 -> 5 -> 21+`, `debug.phx_soft_resets` `0 -> 1 -> 7+`, the
  `phx-zerocopy` watchdog fired, and a WindowServer crash loop ended in a `watchdogd` kernel panic and
  reboot.

The native G2 IB is submitted to `IP_GFX` before the RADV shadow-diff reference submission; once the
native IB hung the shared GFX ring, the following RADV submission never wrote witness 16 and the
Metal command buffer timed out.

## 2. Root cause

### 2.1 Immediate hang: shadow-diff[g2] shadow BO under-allocation → unmapped sample-plane T# reads → GPUVM fault

With `NVMTL_RENDER_SHADOW_DIFF=1`, `nvmtl_vk_native_render_g2_shadow_diff_start()` redirected color0
onto an isolated CPU-mapped VMID-B BO:

- `span = (uint64_t)pitch * (uint64_t)h` = `256 * 64` = **16384 bytes** (`nvmtl_vk.c`), regardless of
  MSAA sample count.
- `nvmtl_vk_shadow_diff_session_alloc()` called `nvmtl_phxn_c_bo_alloc(tc, 16384, 4096, 0, 0, ...)`.
  The VMID-B BO allocator places low-window BOs on a **64 KiB bump cursor** and maps exactly the BO
  size (`map_size = bo[1] = 16384`); GPUVM leaf PTEs are 4 KiB (`Space::mapPages` / `mapEncoded`,
  `shift 12`). The next BO therefore starts at `shadow_va + 0x10000`, leaving the 48 KiB range
  `[shadow_va + 0x4000, shadow_va + 0x10000)` with zero PTEs (unmapped).
- `nvmtl_g2_runtime_capture_override_color0_va(cap, shadow_gpu_va)` changed **only**
  `cap->color[0].gpu_va`; it had no `shadow_bytes` parameter and no size check. The capture kept the
  original 4x MSAA texture's `native_buf_size = 65536`, so the runtime's
  `native_buf_size >= pitch * height * 4` check passed while the shadow BO was only 16 KiB.
- The Wave 14 resolve pass built four 2D `SW_LINEAR` T# descriptors with
  `g2_rt_build_msaa_plane_tdesc()` at `shadow_va + plane * 16384` for planes 0..3 (the offline IB dump
  showed T# WORD0 `0x00002000 / 0x00002040 / 0x00002080 / 0x000020c0`, i.e. `+0/+16K/+32K/+48K`).
  The compiled resolve PS issued four unconditional `image_load` instructions (`0xF0000F84`) using
  those T#s. Planes 1–3 read the unmapped 48 KiB hole → GPUVM fault on `IP_GFX` → ring hang.

If GFX11 linear 4x MSAA writes sample-split planes, the main 4x pass would fault on planes 1–3 at
the same addresses; if it writes differently, the resolve PS still faults reading them. Both paths
are caused by the same 16 KiB shadow BO / 4-plane mismatch. (Without shadow-diff, the real 4x
texture's 64 KiB VMID-B backing is contiguous, so this specific fault is shadow-diff-specific — but
the layout premise below is still wrong.)

### 2.2 Hardware layout boundary: GFX11 4x MSAA is tiled, not linear sample-split (Case B)

GFX11 has **no FMASK/CMASK** (`has_fmask == false` in the GFX11 descriptor contract; RADV allocates
MSAA color through addrlib with a **tiled** swizzle such as `SW_64KB_R_X` / `SW_64KB_S_X` /
`SW_64KB_D_X`, whose swizzle bits interleave the samples). A resolve samples the MSAA surface with an
`SQ_RSRC_IMG_2D_MSAA` T# (`TYPE = 14`, `LAST_LEVEL = log2(samples)`), not four `SW_LINEAR` 2D T#s.

G2 only models 1x `SW_LINEAR` 2D surfaces (`CB_COLOR0_ATTRIB3.SW_MODE = 0`,
`nvmtl_pm4_write_gfx11_tex2d_linear()` T# builder) and has no `ac_surface`/addrlib MSAA geometry
(pitch, slice size, epitch, tile swizzle, sample interleaving). PR #199's premise that "GFX11 linear
MSAA color is sample-split: the four samples live in four planes at `base + sample * pitch_bytes * height`"
is unverified and does not match GFX11's FMASK-free tiled MSAA layout. Wave 11B live evidence only
showed that the 4x main pass did not fault when backed by its 64 KiB buffer and that the stale resolve
suffix produced `2016/4096`; it never validated the linear MSAA layout or 4-plane T# read.

**Disposition: Case B.** GFX11 4x MSAA requires tiled addrlib surface geometry
(`SW_64KB_R_X` + `SQ_RSRC_IMG_2D_MSAA`) that is not yet in `nmplugin`. Per the safety policy we do
not guess or hack the layout; native G2 fails 4x MSAA closed to RADV (which uses the real tiled
surface + `texture2d_ms` resolve and already passes `4096/4096` with 0 faults), while all other Wave
14 features remain native.

## 3. Shared-invariant audit (what was checked and ruled out)

Before changing code, the emitted msaa4x_resolve IB (1227 dwords) and the real-dylib compiled resolve
shaders were dumped and audited offline:

- **Resolve VS (`g2_resolve_vs`) real dylib:** `rsrc1=0x082c0003 rsrc2=0x00000009 rsrc3=0x003fffff
  rsrc4=0x03000001`, `user_sgprs=4`, `attr_ring_sgpr_offset=0`, ends in `s_endpgm`. `USER_DATA_GS_0..3`
  carry the attribute-ring V# (matches `RSRC2.USER_SGPR=4`). `GE_PC_ALLOC=0` matches `LATE_ALLOC_GS=0`.
- **Resolve PS (`g2_resolve_ps`) real dylib:** `rsrc1=0x002cc003 rsrc2=0x00000005 rsrc3=0x007f003f
  rsrc4=0x00080000`, `user_sgprs=2`, `desc_table_sgpr_offset=0`, `spi_ps_input_ena=0x2`,
  `spi_ps_input_addr=0x2`, `spi_ps_in_control=0x8001`, `spi_shader_col_format=4`,
  `cb_shader_mask=0xf`, `spi_baryc_cntl=0x00020000`, `db_shader_control=0x10`, `n_textures=4`,
  `n_samplers=0`. Four `s_load_dwordx8` loads at offsets `0/0x20/0x40/0x60` from `s[0:1]` match the
  Set-0 T# table at `+0/+32/+64/+96`; `USER_DATA_PS_0/1` carried that table BDA.
- **GFX11 iron laws:** (1) NGG-VS user-data base `s8` layout preserved; (2) `alpha_func=ALWAYS` via
  `DB_SHADER_CONTROL=0x10`; (3) `GE_PC_ALLOC` derived from `rsrc4`; (4) PWS flush `RELEASE_MEM`
  (`w1=0x8070f52d`, `w2..w7=0`) split from the 64-bit EOP fence; (5) `SPI_PS_INPUT_ENA/ADDR=0x2`
  (PERSP_CENTER) satisfies the Mesa invariant (never `0x0F00`). None of these caused the hang.
- **Inter-pass barrier (`nvmtl_g2_emit_interpass_barrier`):** emits `VGT_FLUSH` +
  `FLUSH_AND_INV_CB_META`, PWS `RELEASE_MEM` with `FLUSH_AND_INV_CB_DATA_TS | EOP(5) | GLM/GL2 WB+INV |
  GLV/GL1 INV | SEQ_FORWARD | PWS_ENABLE`, `w2..w7=0`, then PWS `ACQUIRE_MEM`
  (`w1=0x00022800`, `w6=0x80000000`, `w7=0x00014381` = GLI/GLK/GLV/GL1/GL2 invalidation + forward)
  and the cold-state resets. This is byte-identical to the live-proven G1 inter-draw barrier / present
  epilogue pattern; not the hang cause.

## 4. Fix

- **Fail-closed 4x MSAA in G2 (`NVMTL_G2_REJECT_MSAA_UNSUPPORTED`):**
  - `nvmtl_g2_classify_pass()` accepts only `sample_count == 1`; any MSAA sets
    `NVMTL_G2_REJECT_MSAA_UNSUPPORTED`. Any `has_resolve` sets `NVMTL_G2_REJECT_RESOLVE`.
  - `g2_rt_encode_pass_internal()` fails before shader compile / ISA registration / Set-0 work:
    4x MSAA + resolve → `NVMTL_G2_FB_UNSUPPORTED_RESOLVE` (`0x800`); 4x MSAA without resolve →
    `NVMTL_G2_FB_UNSUPPORTED_MSAA` (`0x400`). This restores the exact Wave 12/13 live-proven
    `msaa4x_resolve` RADV fallback (`0x800`, `4096/4096`, 0 faults).
  - `nvmtl_g2_validate_ib()` is strictly 1x: 4x `PA_SC_AA_CONFIG`, 4x sample locations,
    `CB_COLORi_ATTRIB.NUM_FRAGMENTS=2`, `DB_Z_INFO.NUM_SAMPLES=2`, `PA_SC_MODE_CNTL_0=0x23`,
    `DB_EQAA=0x00132202`, `DB_ALPHA_TO_MASK=0x00018700` and 4x centroid priority are rejected.
  - `nvmtl_g2_runtime_plan_surface_backing()` refuses 4x MSAA color and 4x depth backing (no linear
    sample-plane backing). The Wave 14 embedded resolve AIR header and fixtures were deleted; the
    runtime resolve continuation code and 4-plane T# builder were removed. The generic
    `nvmtl_g2_emit_interpass_barrier()`, `nvmtl_g2_emit_pass_ex()` and `nvmtl_g2_validate_ib_ex()`
    emitter primitives remain validated for future tiled-MSAA/continuation work.
- **Shared shadow-diff fix:**
  - New `nvmtl_g2_runtime_capture_color0_shadow_span()` returns the required 1x `pitch * height`
    span and refuses any `sample_count != 1` or resolve target.
  - `nvmtl_g2_runtime_capture_override_color0_va(cap, shadow_gpu_va, shadow_bytes)` now requires
    `shadow_bytes >= span` (matching the G1 contract) and refuses MSAA/resolve.
  - `nvmtl_vk_native_render_g2_shadow_diff_start()` uses the span API before allocating and passes
    `s->buf_bytes` to the override; multipass shadow-diff forwards `shadow_bytes` to the G2 override.
- **Probe scene isolation:** `tools/metal_native_render_g2_probe.m` adds repeatable/comma-separated
  `--scene <name>` and `--skip-scene <name>` (validated against the 20-scene table, exit 2 on
  unknown/empty names before any Metal call), a dynamic summary (`scenes/checks/gpu_calls`), offline
  `--self-test` coverage, and reports `msaa4x_resolve` as `unsupported_msaa=1 fail_closed_to_radv=1`.

## 5. Audit of the remaining 13 unreached W14-NM1 scenes

S2-3b aborted at scene #9, so scenes #10–#22 never executed natively on the 780M. Each new W14 path
was audited offline against the GFX11 rules and the real-dylib ISA:

| Scene | Path audit | Verdict |
| --- | --- | --- |
| `multipass_two_pass` | 2-encoder CB; G2 single-pass capture refuses (RADV fallback unless `NVMTL_RENDER_MULTIPASS=1`). Multipass barrier matches the live-proven G1 barrier pattern. | Safe |
| `iosurface_vbo_triangle` | Existing W8A linear IOSurface color0 path; shadow-diff now allocates the full 1x span (pitch×height). | Safe |
| `iosurface_textured_load` | Existing W8A textured/load path; same 1x shadow span fix. | Safe |
| `multi_pipeline_state` | Existing W10 per-draw state delta / pipeline switch; no W14 register change. | Safe |
| `vertex_descriptor_stage_in` | Existing W10 `UChar4` stage_in + inline V# path; unchanged. | Safe |
| `depth_d16_overlap` | 1x `Z_16` + `SW_64KB_Z_X` + `ITERATE_256`, 64 KiB-aligned 128 KiB backing, host 16-bit clear fill (`fill_native` supports elem_bytes=2), `DB_RENDER_CONTROL=0x60`; `failclosed_d16_depth` already ran this native D16 path live at `4096/4096`. | Safe |
| `indexed_u16_u32_draw` | `VGT_INDEX_TYPE` via `SET_UCONFIG_REG_INDEX idx=2` + `PKT3_DRAW_INDEX_2` + `GE_INDX_OFFSET=1`; existing `indexed_quad_u16/u32` passed live. | Safe |
| `instanced_draw` | `PKT3_NUM_INSTANCES(3)` + `VGT_INSTANCE_BASE_ID=0`; `g2_instanced_vs` uses `v8` instance_id (`ES_VGPR_COMP_CNT=3`). | Safe |
| `srgb_and_rgba16f_formats` | `BGRA8_sRGB` CB_INFO `0x00028e0a` (NUMBER_SRGB + SWAP_ALT, eps 0); `RGBA16F` `0x0006070c` (FLOAT + ROUND_MODE=1, downconvert 0); MRT0 shadow span 16384. | Safe |
| `r8_rg8_mask_sample` | R8 `COLOR_8` / RG8 `COLOR_8_8` + `FORCE_DST_ALPHA_1=1`; SRV T# R8/RG8 formats match; MRT0 shadow span 16384. | Safe |
| `multipass_rtt_same_cb` | 2-encoder CB (RADV fallback in S2-3b); with multipass bridge, 1x passes + interpass barrier + matching linear RGBA16F T#. | Safe |
| `failclosed_depth24s8` | Unsupported depth format fails closed to RADV; shadow-diff skips. | Safe |
| `failclosed_msaa2x` | Unsupported 2x MSAA fails closed to RADV; shadow-diff skips. | Safe |

No hidden GFX11 hang was found in the remaining scenes; the only native-vs-shadow mismatch was the
4x MSAA shadow BO/plane path, which is now both fixed and unreachable.

## 6. Offline verification (zero live GPU, zero system mutation)

- `make test-native-render-g2` — core G2 emitter/validator suite (incl. Wave 14C 4x MSAA fail-closed,
  1x-only validator tamper rejection, barrier/continuation primitives).
- `make test-native-render-g2-runtime` — ASan/UBSan mock suite + real Graphics ABI v2 dylib suite
  (`NVMTL_G2_TEST_DYLIB=/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libnullarc_air_nir.dylib`).
- `make test-native-render-multipass`, `make test-native-iosurface-vmidb-shadowdiff`,
  `make test-metal-native-render-g2-probe`, `make test-wave14-nm1`.
- `python3 tools/nullarc_offline_ci.py --jobs 1` — 0 fail / 0 timeout / 0 skipped.
- `python3 -B .github/scripts/privacy_audit.py` — 0 violations.
- Offline `NVMTLDriver` build (zero warnings/errors); no `--live` run was executed.
