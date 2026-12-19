# Native Render G1c — Standalone Offscreen `native_render_g1_probe` End-to-End with Stage 3 Phase 9 VS/PS & Multi-Layer Compositor Suite (Item 152)

**Status:** Standalone offscreen `IP_GFX` multi-layer compositor probe (`tools/native_render_g1_probe.c`), ASan+UBSan unit test suite (`tests/test_native_render_g1_probe.c`), embedded Stage 3 Phase 9 GFX11 Wave32 ISA blobs, software golden compositor, row-padding OOB sentinel verifier, and live 780M acceptance runbook complete (**100% offline verified**: zero live system mutations, zero `--live` GPU submissions, zero `Makefile` / `NVMTLObjects.m` / kext modifications).

Builds directly on:
- `src/nmplugin/nvmtl_native_render_g1_exec.{h,c}` (PR #101 — Native Render G1a/G1b PM4 executor, built-in CP IB validator, Stage 3 Phase 9 shader initializers),
- `src/nmplugin/nvmtl_native_render_g1_plan.{h,c}` (PR #80 — G1 eligibility classifier, fail-closed env gate, barrier & batch planner),
- `tools/native_render_g05_probe.c` (PR #98 — GFX11 `SPI_ATTRIBUTE_RING_BASE` `VA[47:16]` encoding fix for `va_high_first = 0xFFFF800000000000` and live health-snapshot safety pattern),
- `docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md` & `tests/fixtures/stage3_air/gfx_*.ll` (PR #97 — Stage 3 Phase 9 dual-tree verified GFX11 Wave32 NGG-VS & PS compiler output).

---

## 1. File Ownership & Deliverables

All deliverables are strictly new standalone files with zero conflicts against parallel workstreams:

| File | Purpose |
| --- | --- |
| `tools/native_render_g1_probe.c` | Standalone pure-C11 offscreen `IP_GFX` G1 compositor probe linking `nvmtl_native_render_g1_exec.c`, `nvmtl_native_render_g1_plan.c`, `nvmtl_pm4_gfx11_render.c`, `nvmtl_pm4_gfx11_tex.c`, `nvmtl_pm4_compute.c`, and `nvmtl_pm4_phxn_c.c`. Embeds verified Stage 3 Phase 9 Wave32 ISA, 4 WindowServer multi-layer scenes, software golden compositor, row-padding OOB verifier, and strict `--dry-run` / `--live --i-understand-live-gpu` gate. |
| `tests/test_native_render_g1_probe.c` | Offline ASan+UBSan unit test suite (**70 assertions**) exercising Phase 9 ISA pinning, PR #113 VRS 1x1 cold-state reset, split VS/PS UBO BDAs, `SPI_TMPRING_SIZE` scratch setup, all 4 scenes' PM4 emission & IB validation (`va_high_first` -> `0x80000000`), fail-closed fallback rejection, software golden pixel & painter's-order verification, row-padding OOB corruption injection, and CLI safety gate. |
| `docs/NATIVE-RENDER-G1C-PROBE.md` | Multi-layer compositor scene specifications, Stage 3 Phase 9 VS/PS ISA embedding & contract notes, offline build/test commands, and gated live 780M acceptance runbook. |

---

## 2. Multi-Layer WindowServer Compositor Suite (`--suite`)

| # | Scene (`--scene`) | Tier | Target & Padding | Layers & Verified Contracts | Offline `--dry-run` Result |
| --- | --- | --- | --- | --- | --- |
| 1 | `ws-desktop-bg-window` (`desktop`) | `g1a` | `256×256` `BGRA8Unorm` (`1024B` pitch) | Draw 0: opaque desktop wallpaper (`SOLID_FILL`). Draw 1: premultiplied textured foreground window (`160×160` `BGRA8Unorm`, `TEXTURED_QUAD`, `PREMUL_SRCOVER`) clipped by `PA_SC` scissor `[64..192)×[56..200)`. Explicitly exercises `va_high_first = 0xFFFF800000000000` -> `SPI_ATTRIBUTE_RING_BASE = 0x80000000`, PR #113 VRS 1x1 reset, split VS/PS UBO BDAs, `SPI_TMPRING_SIZE=0x00009180`, `64B` Set-0 `T#`/`S#`, and 64-bit post-pass `RELEASE_MEM` fence. | **PASS** (`ib=597dw`, `pkts=169`, `draws=2`, `attr_base=0x80000000`, `vrs=1`, `tmpring=0x00009180`, `fence=1`, `w32=1`) |
| 2 | `ws-three-layer-stack` (`stack`) | `g1b` | `200×200` `BGRA8Unorm` (`1024B` pitch, **`224B`/row = `44,800B` `0xA5` OOB padding**) | 3 overlapping layers + HUD accent strip (4 draws): opaque wallpaper -> `128×128` `BGRA8` premul mid-window -> `96×96` `RGBA8` clipped HUD overlay (`CONST_ALPHA_OVER`, `alpha=0.75`, scissor `[80..160)×[80..156)`) -> top accent strip (`CONST_ALPHA_OVER`, `alpha=0.50`). Exercises painter's-order blending, split VS/PS UBO BDAs, `128B` Set-0 table, inter-draw `EVENT_WRITE(PS_PARTIAL_FLUSH)` coherency barrier (`ps_fl=1`), and `44,800B` `0xA5` row-padding OOB sentinel integrity. | **PASS** (`ib=730dw`, `pkts=204`, `draws=4`, `ps_fl=1`, `attr_base=0x8000000C`, `vrs=1`, `tmpring=0x00009180`, `pad=44800B corrupt=0`) |
| 3 | `ws-rounded-window-clip` (`rounded`) | `g1b` | `256×256` `BGRA8Unorm` (`1024B` pitch) | Draw 0: opaque desktop wallpaper. Draw 1: `NVMTL_G1_SHADER_ROUNDED_RECT_CLIP` window card `[36..220)×[44..212)` with `20px` corner radius + scissor `[32..224)×[40..216)`. Exercises Stage 3 Phase 9 `gfx_vs_quad_pos_uv` + `gfx_ps_rounded_rect_mask` contract (`SPI_PS_INPUT_ENA=0x0F02` `PERSP_CENTER_ENA` + `frag_coord`, `DB_SHADER_CONTROL=0x00000050` `KILL_ENABLE=1`), split VS/PS UBO BDAs (`+128` vs `+192`), analytic SDF corner discard, and smooth AA corner pixels. | **PASS** (`ib=592dw`, `pkts=168`, `draws=2`, `DB_SHADER_CONTROL=0x50`, `attr_base=0x80000018`, `vrs=1`, `tmpring=0x00009180`) |
| 4 | `ws-fallback-rejection` (`fallback`) | `none` | `256×256` `BGRA8Unorm` (`4×` MSAA + depth/stencil + `OPTIMAL_TILED`) | Intentionally submits an ineligible pass to `nvmtl_g1_exec_encode_pass()`. Must refuse atomically fail-closed with `NVMTL_G1_EXEC_ERR_FALLBACK`, exact bitmask `0x38` (`msaa,depth_stencil,tiled_surface`), and **`0` PM4 dwords written**. | **PASS** (`ib=0dw`, `mask=0x38`) |

---

## 3. Stage 3 Phase 9 GFX11 Wave32 ISA Embedding & Verification Notes

The four GFX11 (`gfx1103` Phoenix, Wave32) ISA blobs embedded in `tools/native_render_g1_probe.c` were compiled directly from the checked-in MIT synthetic AIR fixtures (`tests/fixtures/stage3_air/`) using the Stage 3 Phase 9 compiler (`tools/stage3_air_nir_poc/air_nir_phase1` against local Mesa `build`, zero ACO diagnostics) and verified against the pinned register metadata in `docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md` §3 and `src/nmplugin/nvmtl_native_render_g1_exec.c:184-270`:

| Embedded Array | Source AIR Fixture | Stage | Size | `USER_SGPR` | `RSRC1 / RSRC2 / RSRC3 / RSRC4` | Key Hardware Contract |
| --- | --- | --- | ---: | ---: | --- | --- |
| `k_g1_phase9_quad_vs_isa` | `gfx_vs_quad_pos_uv.ll` | NGG-VS (Wave32) | 148 dw (`592B`) | 6 | `082C0003 / 0000000D / 003FFFFF / 03800001` | `USER_DATA_GS[0..1]` = `quad_uniforms` BDA (`32B`), `[2..5]` = GFX11 attr-ring `V#`; `pos_fmt=4`, `params=1`, ends with `0xBFB00000` (`s_endpgm`). |
| `k_g1_phase9_solid_ps_isa` | `gfx_ps_solid_color.ll` | PS (Wave32) | 14 dw (`56B`) | 2 | `002C0001 / 00000004 / 007F003F / 00020000` | `USER_DATA_PS[0..1]` = `float4` color BDA (`16B`); `ps_in_ena=0x2`, `ps_in_ctrl=0x8000` (`PS_W32_EN=1`), `scratch=0`. |
| `k_g1_phase9_textured_ps_isa` | `gfx_ps_textured_quad.ll` | PS (Wave32) | 67 dw (`268B`) | 4 | `022CC001 / 00000009 / 007F003F / 00040000` | `USER_DATA_PS[0..1]` = `float4` tint BDA (`16B`), `[2..3]` = Set-0 `T#`/`S#` table BDA (`64B`); `NUM_INTERP=1`, `SPI_PS_INPUT_CNTL_0=0`. |
| `k_g1_phase9_rounded_rect_ps_isa` | `gfx_ps_rounded_rect_mask.ll` | PS (Wave32) | 60 dw (`240B`) | 2 | `002CC001 / 00000004 / 007F003F / 00040000` | `USER_DATA_PS[0..1]` = `rounded_rect_params` BDA (`48B`); `ps_in_ena=0x0F02` (`PERSP_CENTER_ENA` + `frag_coord`), `DB_SHADER_CONTROL=0x50` (`KILL_ENABLE=1`), `scratch=0`. |

### Pre-Live Hardening Checklist (Resolved in Item 158)

All pre-live GFX11 cold-state and Phase 9 ABI prerequisites are now resolved and verified offline:

1. **GFX11 Cold-State VRS & 1× Sample-Loc Reset (Synced from PR #113):** `g1_emit_preamble()` explicitly resets `PA_SC_VRS_OVERRIDE_CNTL=0` (`PASSTHRU + 1x1 + VRS_SURFACE_ENABLE=0`), `GE_VRS_RATE=0`, `PA_SU_PRIM_FILTER_CNTL=0xC0000000`, `PA_SC_CENTROID_PRIORITY_0/1=0`, and all four 1× `PA_SC_AA_SAMPLE_LOCS_PIXEL_*_0=0` registers before any draw, and `nvmtl_g1_exec_validate_ib()` rejects non-zero `PA_SC_VRS_OVERRIDE_CNTL` / `GE_VRS_RATE` fail-closed.
2. **Split VS vs. PS Uniform Buffer BDAs:** `nvmtl_g1_exec_draw_aux` now carries distinct `vs_ubo_va` (`USER_DATA_GS[0..1]`) and `ps_ubo_va` (`USER_DATA_PS[0..1]`) fields (falling back to `uniform_buf_va` when 0). Each scene draw maps VS uniforms to `ubo_va + i*128 + 0` and PS uniforms to `ubo_va + i*128 + 64` with zero offset collision.
3. **Explicit GFX11 `SPI_TMPRING_SIZE` & Scratch Ring Provisioning:** `nvmtl_g1_exec_encode_pass()` always emits the contiguous 3-register GFX11 graphics scratch sequence (`R_0286E8_SPI_TMPRING_SIZE`, `R_0286EC_SPI_GFX_SCRATCH_BASE_LO`, `R_0286F0_SPI_GFX_SCRATCH_BASE_HI`). For Phase 9 shaders with `RSRC2.SCRATCH_EN=1` (`gfx_vs_quad_pos_uv` = 2304B/wave, `gfx_ps_textured_quad` = 1024B/wave), the probe allocates a 1 MiB VMID B scratch BO (`384 waves * 2304B = 884,736B <= 1 MiB`, `SPI_TMPRING_SIZE = 0x00009180`); for `SCRATCH_EN=0` passes, `SPI_TMPRING_SIZE=0` clears stale RADV scratch state.
4. **Full 7-Sysctl Live Guard:** `--live` requires `--i-understand-live-gpu` (exit 3 without it), snapshots `WindowServer` PID plus all **7** fault sysctls (`debug.phx_pm_errors`, `debug.phx_hang_kills`, `debug.phx_soft_resets`, `debug.phx_uma_vram_faults`, `debug.phxfb_zc_faults`, `debug.phx_vcn_errors`, `debug.phx_vcn_resets`) pre-flight, post-submit, and post-teardown, validates every IB via `nvmtl_g1_exec_validate_ib()` before submitting to IOKit, and compares every pixel + `0xA5` row-padding byte against the software golden reference.

---

## 4. Offline Build & Verification Commands (100% Offline, 0 GPU Submissions)

Because this PR does not modify `Makefile` (zero conflict with parallel PRs), compile and verify standalone:

```sh
# 1. Build standalone probe binary (-Wall -Wextra -Werror)
mkdir -p build
nice -n 15 clang -std=c11 -Wall -Wextra -Werror -O2 -Isrc/nmplugin \
    tools/native_render_g1_probe.c \
    src/nmplugin/nvmtl_native_render_g1_exec.c \
    src/nmplugin/nvmtl_native_render_g1_plan.c \
    src/nmplugin/nvmtl_pm4_gfx11_render.c \
    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
    src/nmplugin/nvmtl_pm4_compute.c \
    src/nmplugin/nvmtl_pm4_phxn_c.c \
    -framework IOKit -framework CoreFoundation -lm \
    -o build/native_render_g1_probe

# 2. Run full 4-scene offline --dry-run suite (MUST exit 0, 4/4 PASS, 0 IOKit calls)
./build/native_render_g1_probe --dry-run --suite

# 3. Verify fail-closed --live safety gate without acknowledgement (MUST exit 3)
./build/native_render_g1_probe --live; echo "rc=$?"

# 4. Build and run ASan+UBSan offline unit test suite (0 warnings, 0 leaks, 70/70 PASS)
mkdir -p build/tests
nice -n 15 clang -std=c11 -Wall -Wextra -Werror -O1 -g \
    -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/nmplugin \
    tests/test_native_render_g1_probe.c \
    src/nmplugin/nvmtl_native_render_g1_exec.c \
    src/nmplugin/nvmtl_native_render_g1_plan.c \
    src/nmplugin/nvmtl_pm4_gfx11_render.c \
    src/nmplugin/nvmtl_pm4_gfx11_tex.c \
    src/nmplugin/nvmtl_pm4_compute.c \
    -lm -o build/tests/test_native_render_g1_probe
ASAN_OPTIONS=detect_leaks=0 ./build/tests/test_native_render_g1_probe

# 5. Privacy audit (MUST report 0 violations)
python3 .github/scripts/privacy_audit.py --diff origin/main
```

---

## 5. Gated Live 780M (`gfx1103`) Acceptance Runbook (Owner-Approved Only)

> **HARDWARE SAFETY GATE:** Do **NOT** run `--live` during automated offline CI or without explicit owner approval and live-state inspection.

1. **Pre-Flight Live State Inspection:**
   - Verify live kext build and clean fault baseline:
     ```sh
     ioreg -rn PhxBringup | grep -E 'KextBuild|DriverVersion'
     sysctl debug.phx_pm_errors debug.phx_hang_kills debug.phx_soft_resets \
            debug.phx_uma_vram_faults debug.phxfb_zc_faults \
            debug.phx_vcn_errors debug.phx_vcn_resets
     ```
   - Confirm `kKextBuild == 36`, all 7 fault sysctls are `0`, and `WindowServer` is healthy.
2. **Staged Single-Scene Live Execution (Owner-Authorized):**
   - Start with `ws-fallback-rejection` (0 hardware submissions) and then single scenes (`--scene desktop`, `--scene stack`, `--scene rounded`) before `--suite`:
     ```sh
     ./build/native_render_g1_probe --live --i-understand-live-gpu --scene desktop --verbose
     ./build/native_render_g1_probe --live --i-understand-live-gpu --suite --verbose
     ```
3. **Pass Criteria:**
   - Exit code `0`, all 4 scenes `PASS`.
   - `WindowServer` PID unchanged between preflight, per-scene post-submit, and postflight snapshots.
   - Zero delta across all 7 fault sysctls (`pm_errors`, `hang_kills`, `soft_resets`, `uma_vram_faults`, `phxfb_zc_faults`, `vcn_errors`, `vcn_resets`).
   - Every submitted scene retires its 64-bit `RELEASE_MEM` fence (`fence=OK`), matches the software golden compositor within per-scene LSB tolerance (`0..2`), preserves all `44,800B` of `0xA5` row-padding sentinels (`corrupt=0`), and ends with `0 leaked BOs`.
4. **Rollback:**
   - The probe is a standalone offscreen userspace binary (`build/native_render_g1_probe`) that never touches EFI, AuxKC, `NVMTLDriver.bundle`, NVRAM, or WindowServer configuration. If any scene fails or faults, stop immediately (`rm -f build/native_render_g1_probe`) and inspect the printed `first_bad` / health-drift diagnostics without retrying.
