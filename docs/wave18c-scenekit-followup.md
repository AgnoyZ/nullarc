# Wave 18C follow-up — SceneKit `!air.arg_unused` buffer BDAs, shadow-diff coherency & Managed VMID-B

- **Scope:** pure userland `NVMTLDriver.bundle` only (no dylib, kext, EFI, NVRAM or reboot).
- **Status:** rebased onto current `main`; the source fixes originally carried by PR #244 are now
  landed as Item 277 (shadow-diff coherency isolation), Item 285 (`air.arg_unused` buffer slots) and
  Item 287 (gated Managed VMID-B snapshot mirror). This document and
  `tests/test_wave18c_followup_contract.py` remain as the cross-item follow-up contract and hold no
  live acceptance claim.
- **Frozen invariants:** `NVMTL_AIR_COMPILER_GFX_TEX_EXT`, `NVMTL_RENDER_G2_PRIVATE_BUF` and
  `NVMTL_RENDER_G2_MANAGED_BUF` remain exact-`"1"` default-OFF; 4x MSAA stays fail-closed
  (`0x400`/`0x800`); `kKextBuild` stays `36`; Wave32 compute interlock untouched.
- **Origin:** first Wave 18C 780M live acceptance (Item 273) found blockers after the AIR
  texture3d/texturecube and `SPI_BARYC_CNTL` gates cleared:
  1. SceneKit 1x CBs refused with `mask=0x10 reason=missing declared VS buffer BDA`.
  2. With `NVMTL_RENDER_SHADOW_DIFF=1`, SceneKit M2 reported `g2_coh_desync_rejects=3`.
  3. After the unused-buffer fix, SceneKit M1 failed at `mask=0x10 reason=VS/PS buffer binding
     lacks valid aligned native VMID B backing` because its vertex/index buffers are Managed.

## 1. Unused AIR buffer arguments (`air.arg_unused`)

**Evidence (captured SceneKit AIR cache, `NVMTL_AIRCACHE`):** `commonprofile_vert` declares three
dense buffer arguments — `scn_frame` (`[[buffer(0)]]`), `scn_node` (`[[buffer(1)]]`) and
`scn_commonprofile` (`[[buffer(2)]]`, marked `!"air.arg_unused"`). SceneKit binds only VS buffers
0 and 1 (plus vertex data at buffer 18); `commonprofile_frag` similarly marks `scn_frame`,
`scn_node`, `u_shadowKernel` and `u_lightIndicesBuffer` as unused while binding only 0 and 3.
The Graphics ABI v2 compiled layout still counts those unused arguments in its dense buffer slots,
so the old runtime required a live Metal BDA for a buffer the shader provably never reads.

**Final implementation (Item 285):**
- `nvmtl_air_nir_parse_graphics_bindings()` keeps the dense slot list (so the compiled layout
  count still matches) and records `buffer_unused_mask[b]` for explicit bare
  `!"air.arg_unused"` buffer arguments (`nvmtl_air_nir_gfx_binding_map` and
  `nvmtl_g1_runtime_compiled_shader`). `nvmtl_air_nir_parse_graphics_buffer_usage()` exposes the
  same dense-slot usage without compiled-layout counts for capture-time liveness. Missing,
  malformed or ambiguous usage metadata fails closed as live (bit stays 0); unused texture/sampler
  metadata never sets a buffer bit.
- G2 draw validation (`nvmtl_native_render_g2_runtime.c`) cross-checks capture-time usage against
  the compiled mask, skips binding presence and Private mirror validation for explicit unused
  declared slots, and fills their dense BDA pair with a safe aligned placeholder BDA from a
  validated live buffer slot or attachment target (never a zero/unbacked VA and never an invalid
  Private binding's VA). Unused slots are excluded from the vertex-descriptor compact union, the
  legacy no-vdescriptor slot-0 stride check and commit native-buffer acquisition.
- A **live** declared buffer missing its binding still fails closed, with exact fields:
  `missing declared VS buffer BDA (slot=%u metal_index=%u vs_mask=0x%08x unused_mask=0x%08x n_buf=%u)`
  (and the PS equivalent). The legacy substring `missing declared VS/PS buffer BDA` is preserved.

## 2. Shadow-diff native shadow pass vs RADV reference coherency

**Evidence:** with `NVMTL_RENDER_SHADOW_DIFF=1`, the G2 native shadow pass renders `color0` to an
isolated shadow BO while RADV remains authoritative for the user's planes and is later submitted as
the pixel-diff reference. The commit bridge nevertheless acquired/released the capture's original
G2 planes (`color0`, depth) through the native coherency state machine and refused later shadow
frames once the RADV reference write latched sticky `desync=1` (`g2_coh_desync_rejects=3` on
SceneKit's four reused snapshot frames).

**Final implementation (Item 277):** `nvmtl_g2_runtime_capture_override_color0_va()` marks the
capture with `shadow_diff_override`; `nvmtl_g2_runtime_capture_shadow_diff_active()` exposes it.
The G2 commit bridge (`nvmtl_g2_commit_ex_locked()` in `nvmtl_vk.c`) skips native coherency
acquisition/release (and therefore the sticky-desync rejection) for that isolated shadow submission
only. Normal (non-shadow-diff) native G2 commits still acquire, check and refuse desynchronized
VMID-B-only planes fail-closed; RADV reference writes still latch desync for any future normal
reuse. The shadow-diff model in `tests/test_wave18c_coherency.c` and
`tests/test_wave18c_m2_shadow_diff_desync.py` pins the state transitions.

## 3. SceneKit Managed vertex/index buffers

After the unused-buffer fix, live SceneKit M1 advanced past `missing declared VS buffer BDA` and hit
`mask=0x10 reason=VS buffer binding lacks valid aligned native VMID B backing`. Driver logs showed
SceneKit's vertex/index buffers are `MTLStorageModeManaged` (VMID-A VRAM + CPU shadow map), so they
had no persistent VMID-B native backing (only Shared and Private/G2 mirrors did).

**Final implementation (Item 287):** a plain Managed buffer gets a persistent read-only VMID-B
snapshot mirror only when `NVMTL_RENDER_G2_MANAGED_BUF=1` (exact `"1"`, default-OFF) in a G2-opted
process. Creation seeds B once from the settled Managed shadow; the mirror policy
(`nvmtl_g2_managed_mirror.h`) permits a shadow -> B snapshot only when `radv_refs == 0 AND
native_read_refs == 0`, copies the whole logical length, issues a full host memory fence, and only
then acquires the native read reference and marks the mirror CLEAN. `didModifyRange:` marks the
snapshot stale; capture bind/IBO hooks mark the managed slot without copying; RADV write/ambiguous
boundaries and native writes latch sticky DESYNC. Item 287 deliberately does **not** port PR #244
`c54fe37`'s bind-time `memcpy` from the Managed CPU shadow into VMID-B (`nvmtl_g2_sync_managed_native_buf`),
because that copy has no ordering with prior RADV or native references; only the ordered
commit-time snapshot is used. Private mirror creation stays behind `NVMTL_RENDER_G2_PRIVATE_BUF`.

## 4. Offline verification

- `make -j2 test-wave18c` / `make -j2 check-wave18c`:
  - `tests/test_air_nir_loader.c` (`test_item285_graphics_buffer_unused_metadata`) and
    `tests/test_native_render_g2_runtime.c` (`test_item285_unused_buffer_slots`) cover explicit
    unused/live slots, safe placeholder BDAs, live-missing fail-closed diagnostics and filtered
    commit acquisition.
  - `tests/test_native_render_g2_runtime.c` covers the `shadow_diff_override` accessor;
    `tests/test_wave18c_coherency.c` and `tests/test_wave18c_m2_shadow_diff_desync.py` cover the
    isolated shadow-diff coherency model.
  - `tests/test_g2_managed_mirror.c` and `tests/test_item287_managed_g2_contract.py` cover the
    ordered Managed snapshot mirror, sticky DESYNC and default-OFF gate.
  - `tests/test_wave18c_followup_contract.py` pins this follow-up contract and the frozen
    `GFX_TEX_EXT` / G2 Private / G2 Managed / 4x MSAA / `kKextBuild=36` invariants.
  - Item 291 (`docs/item291-scenekit-pixel-diff.md`) adds the live-only `--snapshot-out` 1x PNG
    export and the CPU-only `tools/pixel_diff.py` RADV-control comparison test
    (`test-item291-scenekit-pixel-diff`); offline modes remain `gpu_calls=0` and no live run is
    claimed.
- No `libnullarc_air_nir.dylib` rebuild: the compiled layout still includes dense unused-buffer
  slots and the runtime supplies safe placeholders; `libnullarc_air_nir.dylib` stays
  `E9C202C9-9852-39FF-A646-BD0B5D3D0E85` / `adc8e082`.
