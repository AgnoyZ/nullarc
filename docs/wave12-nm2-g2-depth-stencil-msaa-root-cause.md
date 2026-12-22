# Wave 12 W12-NM2 — G2 native depth / stencil+MRT / 4x MSAA+resolve root-cause

> **Superseded in part by Wave 13 W13-NM1** (`docs/wave13-nm1-g2-depth-stencil-deep-root-cause.md`).
> Live Gate S2-5b with this change compiled in (`NVMTLDriver C6144CEB`) reproduced the identical
> `depth_d32f_overlap 0/4096` and `stencil_mrt 2048/4096` symptoms: the actual root cause was
> `DB_RENDER_CONTROL.DEPTH_CLEAR_ENABLE/STENCIL_CLEAR_ENABLE` putting the DB into GFX11 clear-pass
> mode. The `fill_native` plane clear is retained; the clear-enable bits were removed in W13-NM1,
> `TILE_STENCIL_DISABLE` is now 0 with HTILE off, and 1x `PA_SC_MODE_CNTL_0` is 0x22.

Status: offline fix + offline regression only. No live GPU probe was run for this change; the live Gate 5b
numbers below are the pre-fix observation from the W11-NM3 baseline.

## Observed Gate 5b failures (native G2, 780M gfx1103)

| scene | result | first mismatch |
|---|---|---|
| `depth_d32f_overlap` | 0/4096 exact | `(0,0)` got `0,0,0,0`, want `0,255,0,255` |
| `stencil_mrt` rt0/rt1 | 2048/4096 each | `(32,0)` got `0,255,0,255` / `0,0,255,255`, want `0,0,0,255` |
| `msaa4x_resolve` | 2016/4096 | `(63,0)` got `128,64,191,255`, want `255,0,0,255` |

Only `failclosed_d16_depth` refused (`unsupported depth attachment format`); fault counters were 0.

## 1. `depth_d32f_overlap` — depth plane never cleared

**Mechanism.** The probe issues `MTLLoadActionClear` on a Depth32Float attachment with `clearDepth = 1.0`, and
the draw uses `MTLCompareFunctionLess`. The G2 runtime lowers that clear to
`DB_RENDER_CONTROL.DEPTH_CLEAR_ENABLE = 1` plus `DB_DEPTH_CLEAR = 0x3f800000`. But G2 also programs the DB with
HTILE off — `DB_HTILE_SURFACE = 0`, `DB_HTILE_DATA_BASE = 0`, `DB_RENDER_OVERRIDE` forcing HiZ/HiS disabled,
`DB_Z_INFO.SW_MODE = SW_64KB_Z_X` — and on GFX11 those `*_CLEAR_ENABLE` bits act on HiZ/HTILE metadata, not on
the plane. Mesa never sets them anywhere in `src/amd`; RADV clears depth either by writing HTILE metadata
(`radv_fast_clear_depth`) or with a fullscreen meta draw (`emit_depthstencil_clear`,
`src/amd/vulkan/meta/radv_meta_clear.c`).

With no clear, the plane keeps whatever the backing held. The W11-NM3 VMID-B surface allocator zero-fills it
(`nvmtl_vk_native_buf_create_g2_surface`: `memset(host, 0, size)`), i.e. depth 0.0. Every fragment then compares
`z < 0.0` and is rejected, so neither quad draws and the colour target stays at its cleared `0,0,0,0`. That is
exactly the 0/4096, all-zero result — not a Z_FUNC or SW_MODE bug.

**Fix (W12-NM2).** `nvmtl_g2_runtime_encode_pass_internal` now honours `MTLLoadActionClear` on the depth and
stencil planes directly: it calls a new `fill_native` submit-IO bridge (`nvmtl_vk.c:
nvmtl_render_io_fill_native`) that writes the clear pattern into the host-mapped VMID-B BO. A cleared plane
holds one repeated element, so the fill is invariant under the `SW_64KB_Z_X` element permutation and needs no
tiling maths. The mapping is marked native-authoritative via `nvmtl_vk_native_buf_touch`. If the bridge is
absent the pass fails closed (`UNSUPPORTED_CLEAR`) rather than drawing against an uninitialised plane. The
existing `DB_DEPTH_CLEAR` register write is kept (harmless, documents the clear value) but is no longer the
mechanism.

## 2. `stencil_mrt` — `TILE_STENCIL_DISABLE` set on a live stencil plane

**Mechanism.** `g2_emit_depth_stencil` emitted `DB_STENCIL_INFO` with `TILE_STENCIL_DISABLE = 1`
unconditionally. Mesa's `radv_image_tile_stencil_disabled()` returns **false** for any format that carries a
stencil plane, and `ac_init_gfx9_ds_surface` only sets `S_028044_TILE_STENCIL_DISABLE` from that flag. With the
bit set on a `Depth32Float_Stencil8` attachment the DB treats the stencil half as untracked, so
`STENCILFUNC`/`STENCILZPASS` are evaluated against a plane that is never loaded or written: the mask draw's
`REPLACE` never sticks, and the masked `Equal` draw passes everywhere. The probe's left half happens to match
because it is the background colour; the right half is wrongly painted — 2048/4096, first mismatch `(32,0)`.

**Fix (W12-NM2).** `g2_emit_depth_stencil` and the invariant table in `g2_rt_build_pass_tbl` now emit
`TILE_STENCIL_DISABLE = needs_stencil ? 0 : 1` (the bit stays set only for depth-only surfaces). The stencil
plane is also cleared through the same `fill_native` bridge when the pass asks for a stencil clear.

## 3. `msaa4x_resolve` — the "resolve" never sampled the 4x source

**Mechanism.** `g2_rt_emit_resolve_suffix` called `nvmtl_gfx11_ext_emit_resolve()`, which only rebinds CB0 to
the resolve target, sets a fullscreen viewport and issues a 3-vertex draw. It binds no pixel shader, no
NGG-VS, no T#/S# — it expects the caller to have bound a "4x sampling resolve PS" that does not exist. What
actually ran was the caller's last-bound solid-fill PS at stale `USER_DATA_PS` values, painting a flat colour
over the resolve target. The reported first mismatch `128,64,191,255` is such a stale constant (no average of
the red/black source can produce it), and 2016/4096 is the stale content left where the draw did not cover.

A real resolve needs a `texture2d_ms` sampling PS (`nir_txf_ms` ×4 + average, as in
`radv_meta_nir_build_resolve_shader_core`). The AIR front end refuses `texture2d_ms` outright
(`air_nir_frontend.c`), so no such shader can be produced yet.

**Fix (W12-NM2).** The 4x MSAA pass still encodes its full GFX11 MSAA state (`PA_SC_AA_CONFIG`,
sample locations, `CB_COLOR0_ATTRIB.NUM_FRAGMENTS = 2`), but a resolve store action now **fails closed**
(`NVMTL_G2_FB_UNSUPPORTED_RESOLVE`, error names `texture2d_ms`) instead of emitting a draw that paints
garbage. The pass falls back to RADV, which produces the correct average. The follow-up to restore the native
path is the `texture2d_ms` AIR argument + MSAA T# (`TYPE = 2D_MSAA = 14`, `LAST_LEVEL = log2(samples)`,
`SW_MODE = 64KB_R_X = 27`) + the resolve PS.

## Files touched

- `src/nmplugin/nvmtl_native_render_g2.c` — `TILE_STENCIL_DISABLE` parity.
- `src/nmplugin/nvmtl_native_render_g2_runtime.c` — depth/stencil plane clear via `fill_native`, invariant
  table parity, MSAA resolve fail-closed, dead `g2_rt_map_ext_format` removed.
- `src/nmplugin/nvmtl_native_render_g2_runtime.h` — `fill_native` submit-IO callback.
- `src/nmplugin/nvmtl_native_driver.h`, `src/nmplugin/nvmtl_vk.c` — `nvmtl_vk_native_buf_size` +
  `nvmtl_render_io_fill_native` bridge, wired into G2 commit and multipass bridge.
- `src/nmplugin/nvmtl_native_render_multipass.h/.c` — forward `fill_native` to G2 passes.
- `tests/test_native_render_g2_runtime.c` — depth/stencil clear-fill assertions, stencil-info parity,
  MSAA-resolve fail-closed assertions.

## Verification (offline)

- `make test-native-render-g2-runtime` — 650 passed, 0 failed (ASan/UBSan, 0 GPU submissions).
- `make test-native-render-g2` — 138 passed; `make test-native-render-ext` — 909 passed;
  `make test-native-render-multipass` — 232 passed.
- `python3 tools/nullarc_offline_ci.py --jobs 2` — see PR.
- No `src/phxbringup/` change (`kKextBuild` stays 36), no live GPU probe, no system mutation.
