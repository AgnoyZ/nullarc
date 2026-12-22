# Wave 13 W13-NM1 (Item 243) — G2 depth/stencil deep root-cause and fix

Status: offline root-cause, fix, and offline regression only. No live GPU probe, no `sudo`, no
system/kext change (`kKextBuild` stays 36; `src/phxbringup/` untouched).

## 0. Live evidence that forced the deep dive

Wave 12B Gate S2-5b (`metal_native_render_g2_probe --live`, full G2 + AIR→NIR opt-in) ran on the
780M (gfx1103) with `NVMTLDriver C6144CEB` — i.e. **PR #189's `fill_native` host plane clear and
`TILE_STENCIL_DISABLE` change were compiled into the live binary**. The three depth/stencil scenes
failed with byte-identical symptoms to the pre-fix baseline:

| scene | result | first mismatch |
|---|---|---|
| `depth_d32f_overlap` | `0/4096` | `(0,0)` got `0,0,0,0`, want `0,255,0,255` |
| `stencil_mrt_rt0` | `2048/4096` | `(32,0)` got `0,255,0,255`, want `0,0,0,255` |
| `stencil_mrt_rt1` | `2048/4096` | `(32,0)` got `0,0,255,255`, want `0,0,0,255` |

No G2 refuse/fallback line was logged for those scenes (only `failclosed_d16_depth` and
`msaa4x_resolve` refused as designed), so native G2 accepted the passes and produced wrong pixels.
Both failing scenes are the only G2 scenes with a depth/stencil attachment **and**
`MTLLoadActionClear`.

## 1. Offline reproduction of the exact probe passes

The probe's two scenes were rebuilt through the real G2 runtime capture API
(`nvmtl_g2_runtime_capture_*` → `nvmtl_g2_runtime_encode_and_submit`) with the same attachments,
states, viewports and 3-draw lists. Emitted IB before this fix:

`depth_d32f_overlap` (1× RGBA8Unorm, D32F clear=1.0, `Less` + write, 3 draws):

```
DB_RENDER_CONTROL   = 0x00000061   <-- DEPTH_CLEAR_ENABLE(bit0)=1  (STENCIL_COMPRESS|DEPTH_COMPRESS = 0x60)
DB_Z_INFO           = 0x00100183   (Z_32_FLOAT, SW_64KB_Z_X=24, ITERATE_256)
DB_STENCIL_INFO     = 0x20100000   (INVALID, ITERATE_256, TILE_STENCIL_DISABLE=1)
DB_DEPTH_CONTROL    = 0x00000016   (Z_ENABLE, Z_WRITE, ZFUNC=LESS)
DB_Z_READ/WRITE_BASE= va>>8 (+HI)
PA_SC_MODE_CNTL_0   = 0x00000002   (VPORT_SCISSOR only; RADV sets 0x22)
fill_native         = Z plane 4-byte 0x3f800000 over 64 KiB
```

`stencil_mrt` (2× RGBA8Unorm, D32F_S8 clear depth=1.0/stencil=0, 3 draws: bg / mask Replace ref=1 /
Equal ref=1):

```
DB_RENDER_CONTROL   = 0x00000063   <-- DEPTH_CLEAR_ENABLE=1 AND STENCIL_CLEAR_ENABLE(bit1)=1
DB_Z_INFO           = 0x00100183
DB_STENCIL_INFO     = 0x00100181   (STENCIL_8, SW_64KB_Z_X=24, ITERATE_256, TILE_STENCIL_DISABLE=0)
draw 0: DB_DEPTH_CONTROL=0x00000070  DB_STENCIL_CONTROL=0x00000000  REFMASK=0x01ffff00
draw 1: DB_DEPTH_CONTROL=0x00700771  DB_STENCIL_CONTROL=0x00030030  REFMASK=0x01ffff01
draw 2: DB_DEPTH_CONTROL=0x00200271  DB_STENCIL_CONTROL=0x00000000  REFMASK=0x0100ff01
fill_native         = Z plane 4-byte 1.0f (64 KiB), S8 plane 1-byte 0 (64 KiB)
```

Every register offset, bitfield and enum in these sequences was then checked bit-for-bit against
the local Mesa source tree (`src/amd/common/amdgfxregs.h`, `ac_descriptors.c`,
`src/amd/vulkan/radv_cmd_buffer.c`, `radv_image_view.c`, `radv_device.c`,
`src/gallium/drivers/radeonsi/si_clear.c`, `si_state.c`, `radv_pipeline_graphics.h`,
`src/amd/addrlib/inc/addrtypes.h`, `gfx11addrlib.h`).

## 2. Root cause #1 — `DB_RENDER_CONTROL` clear-enable bits are a clear-pass mode, not a plane clear

`R_028000_DB_RENDER_CONTROL` bit 0 `DEPTH_CLEAR_ENABLE` and bit 1 `STENCIL_CLEAR_ENABLE` were set
by W12-NM2 whenever `MTLLoadActionClear` was seen, on the assumption that they are inert with HTILE
off. That assumption is false on GFX11: those bits switch the DB into its **hardware clear-pass
mode**, the single-draw path radeonsi uses for a blitter fast clear — it sets the flag for one
clear draw and clears it immediately afterwards:

- `si_state.c:1732-1733`: `db_render_control |= S_028000_DEPTH_CLEAR_ENABLE(sctx->db_depth_clear) |
  S_028000_STENCIL_CLEAR_ENABLE(sctx->db_stencil_clear);`
- `si_clear.c:1030/1050` set the flags only around `si_blitter_begin(SI_CLEAR)` /
  `util_blitter_clear`; `si_clear.c:1073-1085` clear them right after the blitter draw.

Mesa RADV **never** sets either bit for normal rendering: `radv_gfx11_emit_fb_ds_state()`
(`radv_cmd_buffer.c:5169-5220`) emits `DEPTH_COMPRESS_DISABLE | STENCIL_COMPRESS_DISABLE` only
(`0x60`), and `radv_gfx11_emit_null_ds_state()` / `radv_gfx11_set_db_render_control()`
(`radv_device.c:1838-1860`) only add `MAX_ALLOWED_TILES_IN_WAVE` for MSAA.

Leaving the clear bits set on normal draws corrupts the pass exactly as observed:

- **`depth_d32f_overlap`**: with `DEPTH_CLEAR_ENABLE=1` every draw enters the DB clear path instead
  of the normal Z test/write path, so the three depth-tested quads never reach the colour pipeline
  (and the depth plane is never tested against the host-filled 1.0). The colour target was
  `DontCare` + zero-initialised, hence `0/4096` all `0,0,0,0`.
- **`stencil_mrt`**: `STENCIL_CLEAR_ENABLE=1` puts the DB in stencil clear-pass mode, so the mask
  draw's `REPLACE` write and the test draw's `EQUAL` compare are both bypassed; the full-screen
  green/blue draw paints every pixel. The left half is coincidentally the expected colour, giving
  `2048/4096` with first mismatch at `x=32` on both RTs.

The W12-NM2 host fill is the correct clear mechanism (a cleared plane is one repeated element and
therefore invariant under `SW_64KB_Z_X`), but the hardware clear bits must stay 0 alongside it.

**Fix.** `g2_emit_depth_stencil()` and the runtime expected-register table now emit
`NVMTL_G2_DB_RENDER_CONTROL_HTILE_OFF` = `0x60`
(`DEPTH_COMPRESS_DISABLE | STENCIL_COMPRESS_DISABLE`) for every active depth/stencil pass. The
`depth_clear_enable` / `stencil_clear_enable` pass-descriptor fields were removed. `DB_DEPTH_CLEAR`
/ `DB_STENCIL_CLEAR` are still programmed (documented clear values, matching the prior G2 ABI).

## 3. Root cause #2 — Clear action silently skipped without a host-mapped plane

W12-NM2 gated the fill as `if (load_action == CLEAR && da->z_native_buf)`. If the capture ever had
a 64 KiB-aligned `z_gpu_va` with `z_native_buf == NULL`, the fill would be skipped silently and the
pass would draw against the allocator's zero-fill (depth 0.0 → every `Less` fragment rejected;
stencil 0 vs a non-zero reference → every `Equal` fragment rejected).

**Fix.** `encode_pass_internal()` now fails closed (`NVMTL_G2_FB_UNSUPPORTED_CLEAR`) when a Clear
load action has no host-mapped Z/S plane, as well as when the `fill_native` bridge is absent.

## 4. Root cause #3 — `TILE_STENCIL_DISABLE` parity with Mesa

W12-NM2 forced `DB_STENCIL_INFO.TILE_STENCIL_DISABLE = 1` for depth-only surfaces. Mesa's
`ac_init_gfx9_ds_surface()` (`ac_descriptors.c:1053-1065`) only writes
`S_028044_TILE_STENCIL_DISABLE(state->htile_stencil_disabled)` **inside `if (state->htile_enabled)`**.
G2 always runs HTILE off (`DB_HTILE_SURFACE=0`, `DB_HTILE_DATA_BASE=0`,
`DB_Z_INFO.TILE_SURFACE_ENABLE=0`), so Mesa leaves the bit 0 for both depth-only and stencil
surfaces. G2 now emits `TILE_STENCIL_DISABLE=0` always, making `DB_STENCIL_INFO` byte-exact with
RADV:

- D32F depth-only: `0x00100000` (`FORMAT=STENCIL_INVALID`, `SW_MODE=0`, `ITERATE_256=1`, bit29=0)
- split D32F_S8: `0x00100181` (`FORMAT=STENCIL_8`, `SW_MODE=24`, `ITERATE_256=1`, bit29=0)

## 5. Root cause #4 — 1× `PA_SC_MODE_CNTL_0` missing `ALTERNATE_RBS_PER_TILE`

The shared G0/G1 base preamble writes `PA_SC_MODE_CNTL_0 = 0x2` (`VPORT_SCISSOR_ENABLE` only).
Mesa RADV sets `ALTERNATE_RBS_PER_TILE(1) | VPORT_SCISSOR_ENABLE(1) = 0x22` for every gfx9+ 1×
pass (`radv_cmd_buffer.c:13682-13713`), and the project's own GFX11 ext encoder already defines
`NVMTL_EXT_PA_SC_MODE_CNTL_0_1X = 0x22` / `..._4X = 0x23`. The missing bit controls the RB-to-tile
mapping for the tiled `SW_64KB_Z_X` DB planes G2 now uses.

**Fix.** G2's cold-state preamble emits `PA_SC_MODE_CNTL_0 = 0x22` for 1× passes (4× already
emits `0x23` via the ext MSAA encoder); the runtime expected table and pinned probe IB lengths
(579/831/594 dw, 163/235/168 pkts) were updated.

## 6. Suspects audited and confirmed correct (no change needed)

- **ObjC capture chain** (`NVMTLObjects.m:3580-3650`, `5013-5055`): `nvmtl_g2_fill_depth_plane`
  returns a non-zero 64 KiB-aligned `z_gpu_va` and `z_native_buf` together; the split
  `Depth32Float_Stencil8` path binds `_g2StencilNativeBuf`. Live Gate 5b had no
  `DEPTH_UNALIGNED_OR_LINEAR` refuse, proving both planes were captured. `depthCompareFunction`,
  `depthWriteEnabled`, front/back stencil compare/ops/masks and `setStencilReferenceValue:` /
  `setStencilFrontReferenceValue:backReferenceValue:` are all copied into the per-draw snapshot.
- **Enum mappings**: Metal compare functions `0..7` match `V_028800_FRAG_*` exactly; Metal stencil
  ops `Keep=0, Zero=1, Replace=2, IncrClamp=3, DecrClamp=4, Invert=5, IncrWrap=6, DecrWrap=7` map
  to `V_02842C` `0, 1, 3 (REPLACE_TEST), 5, 6, 7, 8, 9`, identical to `radv_translate_stencil_op()`
  (`radv_pipeline_graphics.h:390-415`).
- **Register addresses/bitfields** (all verified in `amdgfxregs.h` for gfx11):
  `DB_RENDER_CONTROL 0x28000`, `DB_DEPTH_VIEW 0x28008`, `DB_RENDER_OVERRIDE 0x2800C`,
  `DB_HTILE_DATA_BASE 0x28014`, `DB_DEPTH_SIZE_XY 0x2801C` (`X_MAX[13:0]|Y_MAX[29:16]`),
  `DB_STENCIL_CLEAR 0x28028`, `DB_DEPTH_CLEAR 0x2802C`, `DB_Z_INFO 0x28040`,
  `DB_STENCIL_INFO 0x28044`, bases `0x28048..0x28054`, `*_BASE_HI 0x28068..0x28078`
  (`BASE_HI[7:0] = VA[47:40]`), `DB_HTILE_SURFACE 0x28ABC`, `DB_DEPTH_CONTROL 0x28800`,
  `DB_SHADER_CONTROL 0x2880C`, `DB_STENCIL_CONTROL 0x2842C`, `DB_STENCILREFMASK[_BF]
  0x28430/0x28434`, `PA_CL_CLIP_CNTL 0x28810`, `PA_SC_VPORT_ZMIN/MAX_0 0x282D0/D4`,
  `PA_CL_VPORT_XSCALE..ZOFFSET 0x2843C..0x28450`, `SPI_SHADER_Z_FORMAT 0x28710`.
  Bit layouts for `DB_Z_INFO`, `DB_STENCIL_INFO`, `DB_DEPTH_CONTROL`, `DB_STENCIL_CONTROL`,
  `DB_STENCILREFMASK`, `PA_CL_CLIP_CNTL` match the header macros.
- **Viewport / clip**: `PA_CL_VPORT_ZSCALE = max-min`, `ZOFFSET = min`, `ZMIN/ZMAX = min/max`
  match `radv_emit_viewport_state()` (`radv_cmd_buffer.c:4427-4540`);
  `PA_CL_CLIP_CNTL = 0x01080000` (`DX_CLIP_SPACE_DEF` for [0,1] Z, near/far clip enabled) matches
  RADV. `DB_Z_INFO.ZRANGE_PRECISION=0` differs from RADV's initial 1 but only feeds HTILE min/max
  metadata, and HTILE is disabled (`TILE_SURFACE_ENABLE=0`, `FORCE_HIZ/HIS=DISABLE`).
  `DB_RENDER_OVERRIDE=0x2A` explicitly forces HiZ/HiS disabled (RADV leaves it 0 with HTILE off;
  both disable hierarchical metadata). `DB_RENDER_OVERRIDE2=0` vs RADV's
  `CENTROID_COMPUTATION_MODE(1)` (bit 27) affects centroid interpolation only, not depth/stencil.
- **Memory ordering**: `fill_native` writes the CPU mapping of the GTT VMID-B BO before the IB is
  submitted; the pass preamble issues an `ACQUIRE_MEM` GCR invalidate (`GL2_INV|GL2_WB`), and the
  IB staging BO uses the same allocator/mapping path that is live-verified.

## 7. Offline regression coverage

- `tests/test_native_render_g2_runtime.c`
  - `test_p10_3b_clear_actions`: asserts `DB_RENDER_CONTROL == 0x60` with both clear bits 0 for
    depth and stencil Clear, host fill still runs, and Clear without a host-mapped plane or fill
    bridge fails closed.
  - `test_wave13_g2_depth_stencil_scenes`: reproduces the exact `depth_d32f_overlap` and
    `stencil_mrt` multi-draw passes and asserts the full register set: `DB_RENDER_CONTROL=0x60`,
    `DB_Z_INFO=0x00100183`, `DB_STENCIL_INFO=0x00100000/0x00100181`, Z/S bases + HI, size XY,
    clear values, per-draw `DB_DEPTH_CONTROL` / `DB_STENCIL_CONTROL` / `DB_STENCILREFMASK[_BF]`
    sequences, viewport Z transform, clip control, `PA_SC_MODE_CNTL_0=0x22`, draw counts, and both
    host plane fills (64 KiB each).
  - `test_depth_d32f`: `DB_STENCIL_INFO` expectation updated to `TILE_STENCIL_DISABLE=0`.
- `tests/test_native_render_g2_probe.c`: pinned 1× IB lengths updated for the added
  `PA_SC_MODE_CNTL_0` packet.
- `tests/test_wave13_nm1_g2_depth_stencil_deep_fix.py`: source-contract + doc checks; wired into
  `make test-wave13-nm1` and the `wave13-nm1-g2-depth-stencil-deep-fix` suite in
  `tools/nullarc_offline_ci.py` (which also runs `test-native-render-g2-runtime`).
- `tests/test_nmplugin_descriptor_mask.py`: `BASELINE_SHA256` re-pinned for the comment-only
  correction in `nvmtl_vk.c`; `tools/build34_refresh_descriptor.patch` still applies.

## 8. Files changed

- `src/nmplugin/nvmtl_native_render_g2.h` — clear-enable bit documentation, `NVMTL_G2_DB_RENDER_CONTROL_HTILE_OFF`,
  removed dead clear-enable pass fields.
- `src/nmplugin/nvmtl_native_render_g2.c` — `DB_RENDER_CONTROL=0x60`, `TILE_STENCIL_DISABLE=0`,
  1× `PA_SC_MODE_CNTL_0=0x22`.
- `src/nmplugin/nvmtl_native_render_g2_runtime.c` — expected-table parity, fail-closed Clear without
  host plane, removed clear-enable derivation.
- `src/nmplugin/nvmtl_native_render_g2_runtime.h` — `fill_native` contract comment.
- `src/nmplugin/nvmtl_vk.c` — comment-only correction of the `fill_native` rationale.
- `tests/test_native_render_g2_runtime.c`, `tests/test_native_render_g2_probe.c`,
  `tests/test_wave13_nm1_g2_depth_stencil_deep_fix.py`,
  `tests/test_nmplugin_descriptor_mask.py`, `Makefile`, `tools/nullarc_offline_ci.py`,
  `docs/NATIVE-RENDER-G2-3D-PIPELINE.md`.

No `src/phxbringup/` change (`kKextBuild` remains 36); no live probe, no `sudo`, no system mutation.
