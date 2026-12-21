# Wave 11 / W11-NM1 (Item 235) — SurfaceShare Export Lifecycle & Global 64-Entry Cap Saturation Fix

Branch: `AgnoyZ/wave11-nm1-surfshare-lifecycle` (offline-only; no `--live`, no install, no system mutation).
`kKextBuild` remains **36** (`src/phxbringup/` untouched — Wave 11B requires only `NVMTLDriver.bundle` + `NMTrustList.kext`, zero EFI/AuxKC/kext reboot overhead).

## 1. Live Wave 10B Stage S2 Failure Signature

During Wave 10B Stage S2 on a freshly booted Radeon 780M desktop, windowed `CAMetalLayer` present and G2
IOSurface probes failed before reaching native present (`present_native_attempts=0`):

```text
phx surf-share: surface 45 export refused (-2/2)
phx surf-evidence: pid=<pid> op=export-refused surface=45 plane=0 result=-2 status=2 reason=1 used=64 live=64 livecap=1 cap=64 conn=<conn> epoch=5
```

`result=-2` (`PHX_ERR_NO_RESOURCES`), `status=2` (`Refused(NoResources)`), `reason=1` (`ShareNoResEntry`)
with `used=64 live=64 livecap=1 cap=64` exhausted the device-wide kernel `SurfaceShare` registry
(`phx::mm::kShareMaxEntries = 64` in `src/phxbringup/core/mm/surface_share.h`). With export refused, the
drawable had no selector-23 cookie/VA (`drawable descriptor unavailable (sid=45 va=0x0 ... cookie=0)`),
preventing native present/G2 import.

## 2. Root-Cause Audit (`src/nmplugin/` vs `src/phxbringup/`)

The kernel `SurfaceShare` implementation (`src/phxbringup/core/mm/surface_share.{h,cpp}` + `BoTable::closeAll()`)
is sound: every exported BO is tracked in a fixed 64-entry device-wide table (`kShareMaxEntries = 64`),
freed when its last `SharedRef` is released via `PHXN_SS_OP_RELEASE` or when the owning connection closes.
All five saturation causes were in userspace (`src/nmplugin/`):

1. **Global `nvrm610.conf` fan-out across non-consumer desktop apps:**
   `nvrm610.conf` sets `NVMTL_PHX_SURFSHARE=1` globally so `WindowServer` has DCN direct scanout, causing
   every Metal app on the desktop (Dock, Finder, ControlCenter, SystemUIServer, Wallpaper, Terminal, browsers,
   etc.) to register the RADV provider and call `PHXN_SS_OP_EXPORT` on its IOSurfaces. Ordinary apps never
   call `PHXN_SS_OP_IMPORT` and never publish (`ARM`/`COMPOSITE`), yet 15–30 desktop apps × 2–4 writable
   `CAMetalLayer` drawables immediately consumed 40–80 slots from the shared 64-entry global budget.
2. **Eager export of read-only sampled IOSurfaces (especially in `WindowServer`):**
   `nvmtl_surface_image_create()` and `nvmtl_surface_ensure_shared()` (reached from `nvsampleview`/`nvview`)
   unconditionally exported every read-only sampled IOSurface (`MTLTextureUsageShaderRead` /
   `PixelFormatView`), including every composited app window texture, icon, and wallpaper tile. Together with
   `nvmtl_surface_keep` pinning up to 128 roots in `WindowServer`, read-only textures alone saturated the
   64-entry registry even without cross-process consumers.
3. **Unowned, VRAM, and failed-upgrade export leaks (`refs == 0`):**
   - `nvmtl_surface_image_create()` bound a selector-23 export before host import; when `nvmtl_surf_share_import_host()`
     failed (`imported != 0`) or fell back to an ordinary Host BO (`owns == 0`), the binding slot remained
     pinned at `refs == 0` with no `sharedGrant` owner until process exit.
   - The VRAM surface path in `nvmtl_surface_image_create()` called `nvmtl_surf_share_bind_surface()` without
     attaching a refcounted `sharedGrant` to `_vramBuf`, so `-dealloc` -> `nvmtl_vk_buffer_destroy(&_vramBuf)`
     never issued `PHXN_SS_OP_RELEASE`.
   - `nvmtl_surface_upgrade_root_locked()` leaked BOTH the temporary plain Host BO (zeroing `hb` without
     `nvmtl_vk_buffer_destroy(&hb)`) and the unclaimed `refs == 0` binding when `imported == 0 && !owns` or
     `imported != 0`.
4. **Burst churn inside `nvmtl_surface_keep`'s 500 ms grace window:**
   Creating >64 short-lived writable IOSurfaces within `NVMTL_SURF_KEEP_DEFAULT_GRACE_MS` (500 ms) pinned
   dead (`CFGetRetainCount(_surf) == 1`) shared-grant roots in the keep table while grace had not yet elapsed,
   causing surface #65 to hit `NoResources` before normal keep expiry ran.
5. **Stale cache hygiene on `adopt` and explicit `close`:**
   `nvmtl_ss_provider_adopt()` omitted `nvmtl_ss_bindings_invalidate_locked()` (unlike `adopt_client`), and
   `nvmtl_surf_share_close()` cleared `g_ss_bindings[]` without releasing live bindings on an open client.

## 3. Userspace Fixes (`src/nmplugin/` only)

| Area | Change | Files |
| --- | --- | --- |
| Process scoping | `nvmtl_conf_knobs()` calls `nvmtl_surf_share_note_conf_default(1)` when `NVMTL_PHX_SURFSHARE` came from `nvrm610.conf`. When loaded only from conf (`NVMTL_PHX_SURFSHARE=1`), `nvmtl_surf_share_process_eligible()` enables selector-23 only for `WindowServer`, processes opted into native render/G2/present/bus (`NVMTL_RENDER_BACKEND`, `NVMTL_RENDER_ALLOW_PROC`, `NVMTL_RENDER_G2*`, `NVMTL_RENDER_PRESENT`, `NVMTL_BACKEND`), or explicit `NVMTL_PHX_SS_EVIDENCE=1`. Explicit per-process `NVMTL_PHX_SURFSHARE=1` or global `NVMTL_PHX_SURFSHARE=all` remains enabled everywhere. | `src/nmplugin/nvmtl_surf_share.{h,c}`, `src/nmplugin/NVMTLObjects.m` |
| Selective surface-usage scoping + on-demand promotion | `nvmtl_surf_share_usage_eligible(usage, fbo, drawable, want_share)` skips explicit read-only sampled surfaces (`ShaderRead` / `PixelFormatView` without `ShaderWrite` / `RenderTarget` / `fbo` / `drawable` / `_ssWantShare`) while keeping 100% zero-copy Host BO import (`nvmtl_host_import_cb` -> `mem_ref_host=0`, `nvmtl_vk_image_write=0`). `nvmtl_surf_dirty()`, all 5 G1/G2/present `nvmtl_vk_native_iosurface_prepare_import` sites, unified-bus `nvmtlRecordDrawable`, and writable W9-WS descriptor-variant aliases set `_ssWantShare = YES` and call `nvmtl_surface_ensure_shared()` to promote lazily on demand. Normal `newTextureViewWithPixelFormat:` views (`_ownDesc == NO && _usage == 0`) do not spuriously promote. | `src/nmplugin/nvmtl_surf_share.h`, `src/nmplugin/NVMTLObjects.{h,m}`, `src/nmplugin/NVMTLDevice.m` |
| Unowned / VRAM / upgrade leak fixes | Added `nvmtl_surf_share_release_if_unowned()` (releases only when `slot->refs == 0`, preserving any active `refs > 0` owner) and `nvmtl_surf_share_acquire_direct_grant()` (refcounted grant for VRAM `_vramBuf.sharedGrant`). Fixed `nvmtl_surface_image_create()`, `nvmtl_surface_upgrade_root_locked()` (also destroying unused plain Host BO `hb`), `NVMTLRetiredBacking -dealloc` (`_storageView`), and belt-and-suspenders `NVMTLTexture -dealloc`. | `src/nmplugin/nvmtl_surf_share.{h,c}`, `src/nmplugin/NVMTLDevice.m`, `src/nmplugin/NVMTLObjects.m` |
| Proactive dead-shared reclaim under burst churn | Added `nvmtl_surf_share_live_count()` and `nvmtl_surface_keep_reclaim_dead_shared(dev)`. On the cold miss path in `nvmtlNewSurfaceTexture:` (outside `@synchronized(self)`), when `live_count >= 48` (75% of `kShareMaxEntries`), dead (`CFGetRetainCount(_surf) <= 1`) shared-grant entries are evicted from `keep` and released outside the device lock before `nvmtl_surface_make_root()` binds. Active swapchains (`refcount >= 2`) remain pinned; read-only Host BOs are untouched. | `src/nmplugin/nvmtl_surf_share.{h,c}`, `src/nmplugin/NVMTLDevice.m` |
| Adopt & teardown hygiene | `nvmtl_ss_provider_adopt()` invalidates stale binding cache entries; `nvmtl_surf_share_close()` waits for in-flight publish/renegotiate, snapshots live bindings, invalidates state, and issues `phx_ss_release` outside `g_ss_lock` (0 leaks, 0 double-releases). `nvmtl_ss_provider_clear_locked()` remains zero-selector-call because Mesa invokes it right before `IOServiceClose` (where kernel `BoTable::closeAll()` frees shared BOs). | `src/nmplugin/nvmtl_surf_share.c` |

## 4. Why `src/phxbringup/` Was NOT Modified (`kShareMaxEntries = 64` Analysis)

With the five userspace fixes in place, steady-state global `SurfaceShare` occupancy on a full desktop drops
from **64/64 (saturated)** to **~5–18 / 64**:

* Ordinary desktop apps under global `nvrm610.conf`: **0 slots** (filtered by process scoping; zero-copy Host BOs unaffected).
* Read-only composited window/icon/wallpaper IOSurfaces in `WindowServer`: **0 slots** (filtered by usage eligibility; zero-copy Host BOs and W9-WS shared root backing unaffected).
* `WindowServer` active display swapchains + active writable CA targets: **~5–14 slots**.
* Concurrent opt-in native present / G2 probe process: **~2–6 slots** (lazy on-demand promotion, released on dealloc/close).
* Burst-churn dead shared roots: **bounded below 64** by proactive reclaim at `live_count >= 48`.

Because steady-state occupancy stays comfortably below 64 with >40 slots of headroom, raising
`kShareMaxEntries` in `src/phxbringup/` is **not required** for Wave 11B. Keeping `src/phxbringup/` untouched
preserves `kKextBuild == 36` and eliminates EFI/AuxKC/kext staging and reboot risk for Wave 11B deployment
(only `NVMTLDriver.bundle` + `NMTrustList.kext` are updated).

*Future headroom note:* `src/phxbringup/core/mm/surface_share.h` defines `kShareSlotBits = 8`, so if a future
wave intentionally enables cross-process `SurfaceShare` across >40 simultaneous participating apps,
`kShareMaxEntries` can be raised up to `256` in a dedicated kext wave without changing `phxn_surf_share` wire
ABI layout.

## 5. Offline Verification Only

All tests in this wave ran **strictly offline** (CPU + fake selector-23 kernel / ObjC production extraction
under ASan/UBSan; zero GPU/VCN execution, zero live system mutation). Offline results do **not** constitute
live hardware acceptance.

* `tests/test_surf_share_lifecycle.cpp` (`make test-nmplugin-surfshare`, 11 suites): exercises real
  `src/nmplugin/nvmtl_surf_share.c` + `phx_surf_share_c.cpp` + `phx_surf_share_client.cpp` against
  `FakeSurfShareWorld` with `setMaxLiveEntries(64)`: 256-surface churn with 0 `NoResources`, 128 unowned
  cleanups + `refs > 0` owner protection, 128 VRAM direct grants + multi-wrapper refcounting, `close()`
  teardown + reopened numeric BO handle collision safety, and process/usage scoping policy.
* `tests/test_nmplugin_surfshare_lifecycle.py` (`make test-nmplugin-surfshare-lifecycle`): extracts real
  production functions from `NVMTLDevice.m` and `NVMTLObjects.m` under ASan/UBSan (`-Werror`) and verifies:
  100 read-only surfaces with 0 binds/0 slots + on-demand promotion (`nvmtl_surf_dirty`, G2 `_ssWantShare`,
  writable W9-WS alias) without spurious promotion on `newTextureViewWithPixelFormat:`; unowned/failed import,
  VRAM direct grant, and `owns == 0` upgrade temporary Host BO cleanup; 160-surface burst churn within 500 ms
  keep grace under a strict 64-entry cap with 4 active swapchains preserved; and W9-WS shared root backing
  refcounting (1 root + 4 descriptor-variant aliases + epoch upgrade `_retiredBackings` + mixed-order release).
* Existing regressions preserved: `test-nmplugin-surfshare` (all 10 pre-existing suites + new suite),
  `test-nmplugin-surface-epoch`, `test-nmplugin-surface-root-share`, `test-nmplugin-surface-keep`,
  `tests/test_windowserver_opt.py`, `tools/nullarc_offline_ci.py`, and `src/nmplugin/build.sh`.
