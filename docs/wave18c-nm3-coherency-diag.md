# Wave 18C W18C-NM3 (Item 273) — Coherency State-Machine Fix (1D), Multipass `SPI_BARYC_CNTL` Whitelist, Shadow-Diff `mp-refuse` Reason & Diagnostics

- **Item:** 273 (Wave 18C Track 3)
- **Deploy footprint:** pure `NVMTLDriver.bundle` only (no `libnullarc_air_nir.dylib` rebuild, no kext / EFI / NVRAM / reboot)
- **Scope:** `nvmtl_native_buf_coh.h`, `nvmtl_native_driver.h`, `nvmtl_vk.c`, `NVMTLEventSync.m`,
  `nvmtl_native_render_multipass.{c,h}`, `nvmtl_native_render_shadow_diff.{c,h}`, offline tests + this note.
- **Untouched invariants:** `kKextBuild = 36`, Wave32 compute interlock, `phxdebug=1` / `boot-args`,
  4x MSAA fail-closed (`0x400`/`0x800`), `src/phxbringup/**`, `src/phxaccel/**`, `tools/security/**`,
  `tools/stage3_air_nir_poc/**`, `NVMTLObjects.m` / `NVMTLDevice.m` (owned by W18C-NM2), and
  `nvmtl_air_nir_loader.*` / `nvmtl_air_nir_gfx_layout.*` / `nvmtl_gfx11_spi_baryc.h` (owned by W18C-NM1).

---

## 1. Step 1D — Coherency State-Machine Root Fixes

### 1.1 Failed native release restores the pre-acquire clean state

`nvmtl_buf_coh` (`src/nmplugin/nvmtl_native_buf_coh.h`) now tracks the state a native acquire group started
from and whether any release in the group wrote:

- `native_started_clean` / `native_group_wrote` (set on the `in_flight_native_refs` `0 -> 1` transition).
- `nvmtl_coh_native_release(c, gpu_wrote)`:
  - `gpu_wrote != 0` sets `native_group_wrote = 1` and `state = NVMTL_COH_NATIVE`.
  - when `in_flight_native_refs` reaches `0` and the group started from `NVMTL_COH_BOTH_CLEAN` with
    `native_group_wrote == 0`, `state` is restored to `NVMTL_COH_BOTH_CLEAN`; otherwise it stays `NATIVE`.
  - both flags are reset when the group drains.
- Nested concurrent acquires (`0 -> 1 -> 2`) are handled: only if **every** release in a clean-started group
  has `gpu_wrote == 0` does the state restore to `BOTH_CLEAN`. Any single `gpu_wrote == 1` keeps `NATIVE`.
- Overwrite-aware recovery acquires (`nvmtl_g2_coh_overwrite_acquire`) explicitly never mark a group as
  clean-started.

Result: a native G2 commit that acquires its VMID-B plane refs and then fails compile / validation / encode
without submitting (`nvmtl_g2_bridge_release_refs` -> `nvmtl_vk_native_buf_release(nb, 0)`) no longer leaves
the plane marked `NATIVE`. The immediately following RADV fallback boundary sees `BOTH_CLEAN` (`need = 0`) and
does not latch `desync` for a sampled-only plane.

### 1.2 RADV read-only vs write classification

A RADV fallback submission that touches a G2 VMID-B-only plane (`radv_map == NULL`) is classified conservatively:

- Pure-C classifier in `nvmtl_native_driver.h`:
  - `NVMTL_G2_RADV_ACCESS_UNKNOWN / _READ / _WRITE`, `nvmtl_g2_plane_lookup()`,
    `nvmtl_g2_radv_plane_access()`, `nvmtl_g2_radv_plane_wrote()`.
  - Returns `READ` **only** when all positive proofs hold: the plane is listed in the CB's G2 plane usage table
    (`_g2Planes` snapshot), it is not a full-overwrite attachment (`NVMTL_G2_PLANE_F_OVERWRITE`), the part/CB
    ran no blit / compute / other encoder, and every texture referencing the plane declares positive
    `MTLTextureUsageShaderRead`-only usage (non-zero usage, no `RenderTarget`, no `ShaderWrite`, no storage
    twin, not framebuffer-only, not a dirty surface write). Everything else fails closed to write.
  - Optional explicit per-CB marks (`NVMTL_G2_RADV_ACCESS_WRITE` / `_READ`) override the heuristic; an
    explicit `READ` is still overridden by a full-overwrite attachment in the same CB.
- `NVMTLEventSync.m`:
  - `NVMTLSubmissionPart` snapshots the CB's `_g2Planes` table, encoder-sequence classification
    (`g2HadWriteEncoder`: any non-render encoder or unclassified sequence fails closed), and explicit marks at
    seal time.
  - `nvmtl_native_radv_after(part, ok)` releases `root->_g2NativeBuf` / `root->_g2StencilNativeBuf` through
    `nvmtl_vk_native_buf_after_radv_ex(nb, ok, radv_wrote)`; MTLBuffer and buffer-backed texture planes stay
    on the conservative `after_radv(nb, ok)` path.
- `nvmtl_vk.c`:
  - `nvmtl_vk_native_buf_after_radv_ex(p, ok, radv_wrote)` passes `gpu_wrote = (ok && radv_wrote)` into the
    state machine. The 2-argument `nvmtl_vk_native_buf_after_radv(p, ok)` forwards `radv_wrote = 1`.
  - `nvmtl_coh_radv_release(c, 0)` keeps `NVMTL_COH_BOTH_CLEAN` when the RADV group started from
    `BOTH_CLEAN` and no member wrote (`radv_started_clean` / `radv_group_wrote`), and otherwise preserves the
    previous `BOTH_CLEAN -> NATIVE` behavior (B authoritative after a NATIVE -> RADV sync).
- Fail-closed guarantees preserved:
  - A plane in `NVMTL_COH_NATIVE` (native GPU wrote VMID-B) still sees `need = 1` at the RADV boundary; without
    a RADV alias that latches `desync = 1` even for a read-only RADV pass (A would be stale).
  - A RADV write (`radv_wrote = 1`) still calls `nvmtl_coh_radv_release(c, 1)`, sets `NVMTL_COH_RADV` and
    latches `desync = 1` when `!has_radv_alias`.

#### Optional `NVMTLObjects.m` integration hooks (owned by W18C-NM2)

Two clean hooks are declared in `nvmtl_native_driver.h` and implemented in `NVMTLEventSync.m`; they are inert
until wired and default to fail-closed:

```c
void nvmtl_cb_g2_plane_mark_write(void *cb, void *native_buf);
void nvmtl_cb_g2_plane_mark_read(void *cb, void *native_buf);
```

Suggested wiring (integration step, after W18C-NM2 merges):

1. In `NVMTLObjects.m` `nvmtl_g2_fill_color_att()` call sites (`:3977-3983`), `nvmtlBuildPass` depth/stencil
   (`:4076-4087`), and the blit destination paths:
   ```c
   nvmtl_cb_g2_plane_mark_write(e->_cb, g2ca.native_buf);          /* color / depth / stencil attachment */
   nvmtl_cb_g2_plane_mark_write(e->_cb, g2ca.resolve_native_buf);  /* resolve destination */
   nvmtl_cb_g2_plane_mark_write(_cb, dst_native_buf);              /* blit / copy destination */
   ```
2. In `-[NVMTLRenderCommandEncoder setFragmentTexture:atIndex:]` (`:5083-5096`) and buffer bindings (`:4107`):
   ```c
   nvmtl_cb_g2_plane_mark_read(_cb, fRoot->_g2NativeBuf);          /* sampled read */
   nvmtl_cb_g2_plane_mark_read(_cb, fRoot->_backBuf->_nativeBuf);
   nvmtl_cb_g2_plane_mark_read(_cb, nb->_nativeBuf);
   ```
   This tightens classification for textures created with `MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead`
   that are only sampled in a given CB (the unmarked heuristic fails closed to write for those).

### 1.3 Full-plane CPU upload clears sticky desync

- `nvmtl_native_buf_coh.h`: `nvmtl_coh_mark_full_cpu_upload(c)` returns `1` and resets state to
  `NVMTL_COH_BOTH_CLEAN` (clearing group flags) only when `in_flight_native_refs == 0` and
  `in_flight_radv_refs == 0`; otherwise returns `0` and leaves the state untouched.
- `nvmtl_vk.c`:
  - `nvmtl_vk_native_buf_mark_cpu_upload_ex(nb, full_plane)`:
    - `full_plane != 0` and idle refs: clears `nb->desync = 0` and restores `BOTH_CLEAN`.
    - `full_plane == 0`: keeps the existing fail-closed behavior (partial upload never clears `desync`).
  - `nvmtl_vk_native_buf_mark_cpu_upload(nb)` forwards `full_plane = 0` (backwards compatible).
- Suggested 2-line integration upgrade in `NVMTLObjects.m` `nvmtl_g2_native_buf_upload_region()` (`:1882`):
  ```c
  const int full_plane = (level == 0u && x == 0u && y == 0u && w == iw && h == ih && layers <= 1u);
  nvmtl_vk_native_buf_mark_cpu_upload_ex(root->_g2NativeBuf, full_plane);
  ```
  For a multi-layer 2D array, a single `replaceRegion:slice:` call only covers one layer; integration should
  pass `full_plane = 1` only after all layers have been uploaded (or keep `layers <= 1u`).

---

## 2. Step 1C — Multipass `SPI_BARYC_CNTL` 1x Whitelist

`src/nmplugin/nvmtl_native_render_multipass.c`:

- Includes `nvmtl_gfx11_spi_baryc.h` (W18C-NM1) via `__has_include`, with the identical fallback contract
  (`NVMTL_GFX11_SPI_BARYC_SAMPLE 0x00020000u`, `NVMTL_GFX11_SPI_BARYC_CENTER 0x00000000u`,
  `nvmtl_gfx11_spi_baryc_valid_1x_raw()`, `nvmtl_gfx11_spi_baryc_valid()`).
- Invariant 5 (`nvmtl_mp_validate_ib`) accepts `{0x00000000, 0x00020000}` at every draw and rejects every
  other value with the offending hex value:
  `"SPI_BARYC_CNTL=0x%08x not in {0x00000000, 0x00020000} (GFX11 1x invariant)"`.
- `baryc_invariant_count` counts valid `{0x00000000, 0x00020000}` writes.
- Cold-state preamble resets stay at `0x00020000` (`nvmtl_mp_emit_interpass_barrier`).
- Header docs (`nvmtl_native_render_multipass.h`) updated to describe the two-value 1x whitelist.

---

## 3. Area 3.1 — Non-Empty `reason=` in `nvmtl-g2: mp-refuse` on Shadow-Diff Skip

- `nvmtl_native_render_multipass.{h,c}`:
  - `#define NVMTL_MP_HAS_NOTE_SKIP_REASON 1`
  - `void nvmtl_mp_note_skip_reason(const char *reason)` sets the multipass TLS error string to a static
    literal, forces `mp_tls_fail_mask = 0` and does **not** touch multipass fallback histograms/counters
    (`mp_mask=0x0 g2_mask=0x0` stays truthful for a non-encode skip).
- `nvmtl_native_render_shadow_diff.{h,c}`:
  - `const char *nvmtl_g1_shadow_diff_skip_reason_str(uint32_t skip_code)` maps every
    `nvmtl_g1_shadow_diff_skip_reason` to a non-empty static literal naming the exact enum (e.g.
    `"shadow-diff skips same-CB multi-pass sequences (NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED)"`).
- `nvmtl_vk.c` (`nvmtl_vk_native_render_multipass_shadow_diff_start`):
  - Every skip path (`DISABLED`, missing capture, `MULTIPASS_UNSUPPORTED`, `NO_TARGET_GEOM`,
    `UNSUPPORTED_FMT`, allocation failure, `NATIVE_SUBMIT_FAIL`) calls `nvmtl_mp_note_skip_reason(...)` so the
    existing commit-site `mp-refuse` line in `NVMTLObjects.m` always prints a non-empty `reason=`.

---

## 4. Diagnostics under `NVMTL_RENDER_G2_LOG=1`

- G2/G1/multipass commit desync reject sites (`nvmtl_vk.c`): `nvmtl_vk_g2_desync_reject_log()` emits a bounded
  line naming the site (`g1_commit` / `g2_commit` / `mp_commit`), offending plane index, role derived from the
  plane usage flags (`overwrite` / `unsafe` / `other` / `unknown`), `desync`, `coh.state`,
  `in_flight_native`, `in_flight_radv` and `allow_overwrite`. No raw GPU VA is logged.
- RADV boundary latch (`nvmtl_vk_native_buf_before_radv` / `nvmtl_vk_native_buf_after_radv_ex`): a bounded
  per-plane log (`nb->desync_logged`, at most two lines per plane) replaces the single process-global
  `said_once` for the diagnostic path while keeping the first global `nvlog` line. It reports
  `g2_surface`, `coh`, `desync`, in-flight refs, `has_alias`, `act` and `radv_wrote`.
- Blit fallbacks (`nvmtl_vk.c`): `nvmtl_vk_blit_fallback_log()` logs a bounded per-fallback line with the site,
  `nvmtl_blit_fallback_reason_name(why)`, op count, first op kind, candidate flag and whether src/dst backings
  are G2 surface planes (`_g2NativeBuf`), so `blit_native_fallbacks=2` is explainable in M1.
- Full-plane CPU upload desync clearance logs a bounded `coh full-plane cpu upload cleared sticky desync` line.

---

## 5. Offline Verification

All commands are strictly offline (no live GPU probes, no Metal device creation, no sudo, no system changes):

```sh
# Pure-C coherency / multipass / cross-track C suites (ASan+UBSan, -Wall -Wextra -Werror)
clang -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
  -Isrc/nmplugin -Isrc/common tests/test_wave16_nm3_coherency.c src/common/phx_ctx_recovery.c \
  -o build/tests/test_wave16_nm3_coherency
ASAN_OPTIONS=detect_leaks=0 build/tests/test_wave16_nm3_coherency

clang -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
  -Isrc/nmplugin tests/test_wave18c_coherency.c -o build/tests/test_wave18c_coherency
ASAN_OPTIONS=detect_leaks=0 build/tests/test_wave18c_coherency

# test_native_render_multipass / test_wave18b_integration_cross_track use the existing Makefile link
# line (see Makefile test-native-render-multipass / test-wave18b-integration).

python3 -B tests/test_wave18b_multipass_clear.py
python3 -B tests/test_wave18b_integration_cross_track.py
python3 -B tests/test_wave18c_diag_contract.py
```

`tests/test_wave18c_coherency.c` covers:

1. Clean `BOTH_CLEAN -> native_acquire -> native_release(gpu_wrote=0)` restores `BOTH_CLEAN`; the following
   RADV boundary with `has_alias=0` does not latch `desync`.
2. Nested acquires (`0->1->2`): all-clean restores `BOTH_CLEAN`; any `gpu_wrote=1` keeps `NATIVE` and a
   subsequent RADV boundary without an alias latches `desync=1`.
3. `BOTH_CLEAN` + read-only RADV pass stays `BOTH_CLEAN` (`desync=0`) and a later native acquire succeeds.
4. `NATIVE` (after a native write) + read-only RADV pass still fails closed (`desync=1`).
5. `BOTH_CLEAN` + RADV write sets `RADV` and latches `desync=1` without an alias.
6. Sticky `desync=1`: partial CPU upload keeps `desync=1`; full-plane upload with idle refs clears it and
   restores `BOTH_CLEAN`; full-plane upload with in-flight native or RADV refs refuses to clear.
7. `nvmtl_g2_radv_plane_access()` / `nvmtl_g2_plane_lookup()` conservative classifier truth table.

`tests/test_native_render_multipass.c` and `tests/test_wave18b_integration_cross_track.c` cover the
`{0x00000000, 0x00020000}` whitelist, hex rejection message for `0x00010000`, `0x00030000`, `0x00120000`,
`0x01020000`, `0x00020001`, `0xFFFFFFFF`, and `nvmtl_mp_note_skip_reason()` leaving `mp_mask=0x0` and the
multipass fallback counters untouched.
