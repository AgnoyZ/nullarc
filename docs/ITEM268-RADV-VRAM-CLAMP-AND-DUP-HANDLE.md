# Item 268 — RADV Darwin `reserved[3..7]` VRAM Clamp Collision and `0009` Duplicate-Handle Patch

Date: 2026-12-23. Scope: **offline userspace Mesa/RADV only**. No `sudo`, no live GPU
probe, no change to `/Library/GPUBundles/`, `/System/`, EFI, AuxKC, NVRAM, SIP or AMFI,
no reboot, and no in-place mutation of the reference Mesa checkout.

## 1. Root cause

The live `libvulkan_radeon.dylib` and the reference checkout
(`~/gpu/stage3-phase0/mesa`, HEAD `eb311cd6a7e`) share the same 192-byte info block
(`struct phxn_info` in `src/phxbringup/PhxNativeABI.h:364-376` is layout-identical to
`struct n48n_info` in Mesa's `include/darwin/navi48_native_abi.h`). Two ABIs use its
reserved words differently:

| word | Navi48 kext ABI 1.10 (`n48n_info`) | NullArc Phoenix (`PhxNativeABI.h`, `PhxNativeClient.cpp:289-295`) |
|---|---|---|
| `reserved[2]` | ABI minor (10 / 11) | `PHXN_ABI_MINOR` = 12 |
| `reserved[3]` | `N48N_BUDGET_*` flags (bit 0 = `N48N_BUDGET_VALID`) | `PHXN_VCN_ABI` / `PHXN_SURF_SHARE_VERSION` (both 1 when `debug.phx_vcn_vt` or `debug.phx_surfshare` is on) |
| `reserved[4..5]` | VRAM budget CAP (bytes) | recovery telemetry: `hang_count`, `innocent_drops` |
| `reserved[6..7]` | bytes still AVAILABLE (bytes) | recovery telemetry: `state_role`, `global_bans_and_trips` |

`acd_info_memory()` in `src/amd/common/darwin/ac_darwin_drm.c` applied the legacy
budget whenever `reserved[3] & 1` was set. Once the launchd gates enabled
`debug.phx_surfshare=1` and `debug.phx_vcn_vt=1`, every subsequently created client
had `reserved[3] = 1` and (on a healthy context) `reserved[4..7] = 0`, so
`acd_apply_budget()` computed `cap = 0`:

- `vram.total_heap_size = min(vram_total, 0) = 0`
- `cpu_accessible_vram.total_heap_size = min(vram_vis_total, 0) = 0`
- RADV's APU split then used only `gtt_cap = 2048 MiB`:
  `DEVICE_LOCAL = align64(2/3 × 2048 MiB, 4096) = 1365.3359 MiB` instead of
  `align64(2/3 × (4800 + 2048) MiB, 4096) = 4565.3359 MiB` (**−70.1%**)
- `AMDGPU_INFO_VRAM_USAGE` returned `reserved[6..7]` (telemetry) instead of real usage.

The same collision would clamp a hung context's heap to `hang_count` bytes.

## 2. Patch 0010 — retire the legacy clamp

`mesa-patches-build34/0010-radv-darwin-no-reserved3-vram-clamp.patch` (userspace-only;
no kernel ABI or `kKextBuild` change) touches three files:

1. `src/amd/common/darwin/ac_darwin_budget.h` — documents the ABI collision and retires
   the decode: `acd_budget_valid()` always returns `false`, `acd_apply_budget()` is a
   no-op, and the `cap`/`avail`/`used` decoders are removed so nothing can read Phoenix
   telemetry as a budget. A heuristic gate on `reserved[2]` (Navi48 10/11 vs Phoenix 12)
   was rejected: the block has no owner tag and both minor sequences keep advancing.
2. `src/amd/common/darwin/ac_darwin_drm.c` — `AMDGPU_INFO_VRAM_USAGE` reports
   `vram_total - vram_free` directly; the heap info keeps the kernel's real
   `vram_vis_total + vram_hi_total` and `cpu_accessible_vram = vram_vis_total`.
3. `src/amd/common/darwin/test/acd_budget_test.c` — updated to assert that Phoenix
   `reserved[3]=1` (zero and non-zero telemetry) and legacy ABI 1.10-shaped words never
   validate or modify the heap info.

Patch 0009 (`0009-radv-darwin-clear-bo-table-before-kext-free.patch`) and 0010 touch
disjoint regions of `ac_darwin_drm.c` and apply sequentially in either order.

## 3. Offline verification

```sh
nice -n 15 python3 -B tests/test_item268_radv_vram_clamp_patch.py
nice -n 15 python3 -B tests/test_item268_radv_vram_clamp_patch.py --mesa-source ~/gpu/stage3-phase0/mesa
```

The test checks both patches' syntax/semantics, applies 0009 + 0010 sequentially
(forward and reverse, both orders) to a temp copy of the Mesa tree, compiles and runs
the tree's updated `acd_budget_test.c`, and builds the actual `acd_info_memory()` text
from the pre- and post-patch `ac_darwin_drm.c` under ASan/UBSan with a NullArc-shaped
info block (`vram_vis_total = 4800 MiB`, `vram_hi_total = 0`, `gtt_cap = 2048 MiB`,
`reserved[3] = 1`, `reserved[4..7] = 0`):

| quantity | before patch | after patch |
|---|---|---|
| `vram.total_heap_size` | 0 | 4800 MiB |
| `cpu_accessible_vram.total_heap_size` | 0 | 4800 MiB |
| `AMDGPU_INFO_VRAM_USAGE` (real usage 512 MiB) | 0 | 512 MiB |
| APU `DEVICE_LOCAL` heap | 1365.3359 MiB | 4565.3359 MiB |

The reference Mesa checkout remains untouched (`git status --porcelain` empty).

## 4. Provenance of the live `libvulkan_radeon.dylib` (read-only)

Live artifact: `/Library/GPUBundles/nvmtl/libvulkan_radeon.dylib`, 20,875,408 bytes,
`LC_UUID CA6BCA4B-CA86-3416-B696-9283FE158C6C`, file SHA-256
`4725e09eb36657ac9494e4d51f33993ca3ebb94c454b5cfa22fa6f7328f2b7ef`.

`docs/V2-SURFACE-TRIAL-PACKAGE.md` records the paired candidate (commit `a6b1496`,
2026-12-06) as **Mesa `b66b7e4b` + candidate patches 01..19 + `mesa-patches-phoenix-work`
0008..0013**, sealed raw dylib SHA-256 `cc6cba9c...` with the same `CA6BCA4B` UUID
(the live file hash differs because the installed copy is code-signed).

Read-only disassembly/symbol checks confirm that provenance:

- exports `radv_darwin_n48n_call`, `radv_darwin_n48n_bo_handle`,
  `radv_darwin_set_service_class` (Navi48 patches 0008/0009) **and** nine
  `radv_darwin_surf_share_*` symbols from work patches 0008..0013;
- `_acd_bo_free` (`0x2ebbb0`) tests a `bool external` byte at struct offset `0x4e`
  before `acd_kext_bo_free` — that field is added by work patch
  `0009-radv-darwin-nominate-canonical-bo.patch`, absent from the reference checkout;
- `_acd_info_memory` (`0x2ec6a0`) contains the legacy clamp branch at `0x2ec708`
  (`testb $0x1, -0x24(%rbp)` → `jne 0x2ec7e6`);
- `_acd_bo_free` still clears `core->bos[handle]` **after** `acd_kext_bo_free`
  (`0x2ebc2a` then `0x2ebc32-0x2ebc5f`), so patch 0009 is **not** in the live dylib.

### Reference checkout is a different Mesa base

`~/gpu/stage3-phase0/mesa` is Mesa `f5cb8ee032a` + 8 Navi48 commits (HEAD
`eb311cd6a7e`, `N48N_ABI_MINOR 11`). It matches Cobalt64 patches 0001..0009, not
`b66b7e4b` + candidate patches 01..19. The Phoenix/work patches do not apply to it
(missing candidate-patch base), and the sealed `build/surface-fix-*/mesa-src` tree is
not present on this machine. The live dylib therefore **cannot be reproduced
byte-for-byte from the available checkout**, and a dylib built from it is a
compile/verification artifact, not a live replacement candidate (it lacks the
selector-23 surf-share extensions).

## 5. Dry-run build from the reference checkout (isolated, offline)

A throwaway copy was exported with `git archive HEAD` (the reference tree was not
modified), patches 0009 + 0010 were applied, and the dylib target was built under
`nice -n 15 -j2` with the same meson options as the existing build directory:

```sh
mkdir -p /tmp/mesa-item268-test/src && cd ~/gpu/stage3-phase0/mesa
git archive HEAD | tar -x -C /tmp/mesa-item268-test/src
cd /tmp/mesa-item268-test/src
git apply .../mesa-patches-build34/0009-radv-darwin-clear-bo-table-before-kext-free.patch
git apply .../mesa-patches-build34/0010-radv-darwin-no-reserved3-vram-clamp.patch
meson setup build src -Dbuildtype=release -Dvulkan-drivers=amd -Dgallium-drivers= \
  -Dplatforms= -Dllvm=disabled -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false \
  -Dgles1=disabled -Dgles2=disabled -Dxmlconfig=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
  -Dzstd=disabled -Dbuild-tests=false -Dvulkan-layers= -Dtools=
nice -n 15 ninja -C build -j2 src/amd/vulkan/libvulkan_radeon.dylib
```

Result: **build succeeded** (775 steps, exit 0) from Mesa `f5cb8ee032a` + 8 Navi48
commits (HEAD `eb311cd6a7e`) + patches 0009 + 0010. The dry-run dylib is 20,698,056
bytes, UUID `EF7086FC-3EE4-320A-A26F-2136D6E00990`, SHA-256
`5f0207df67b1d0e0f43fc13c520f3e09df98cc5b4ae16783f15ba95102d66247`, copied to
`/Users/Shared/nullarc-item268-mesa-stage-20261223/libvulkan_radeon.dylib`; the temp
source/build was deleted afterwards.

Read-only `llvm-objdump`/`nm`/`otool` checks on that artifact:

- `_acd_info_memory` is inlined into `_acd_ioctl`. `AMDGPU_INFO_VRAM_USAGE` (query
  `0x10`, `0x2eb0c2`) computes `vram_total - vram_free` (`subq %rsi, %rdx; movq %rdx,
  (%r15)`) with no `reserved[3]` test; no `testb $0x1, -0x24(%rbp)` budget branch exists
  anywhere in the dylib (0 matches).
- The `AMDGPU_INFO_MEMORY` branch (`0x2eb35e`) stores the real `vram_total` into
  `vram.total_heap_size`/`usable_heap_size`, `vram_total - vram_free` into
  `heap_usage`, `vram_vis_total` into `cpu_accessible_vram`, and `3/4` into
  `max_allocation`; there is no clamp.
- `_acd_bo_free` (`0x2eb690`): unmap → `bo_lock` → clear `core->bos[handle]` under the
  `0xfff` (`N48N_MAX_BOS - 1`) bound (`0x2eb6fe-0x2eb70d`) → unlock → `_acd_kext_bo_free`
  (`0x2eb72a`): clear-before-free is compiled in.
- `_acd_bo_alloc` dup branch (`0x2eb61a-0x2eb632`) calls `_acd_kext_bo_free` (`0x2eb625`)
  and then returns `0xfffffffb` (`-EIO`): the kernel BO is released.
- Exports `radv_darwin_n48n_call`, `radv_darwin_n48n_bo_handle`,
  `radv_darwin_set_service_class` and the scanout symbols, but **no**
  `radv_darwin_surf_share_*` exports. `otool -L` shows host `/opt/local/lib/libz.1.dylib`
  and `/opt/local/lib/libSPIRV-Tools.dylib` instead of the live system-only libz.
  This confirms the dry-run artifact is a verification build, not a drop-in live
  replacement; the staging build must use the sealed candidate source tree and the
  recorded toolchain.

## 6. Staging recipe for an owner-approved live candidate (NOT run here)

1. Start from the exact source tree that produced the live dylib (Mesa `b66b7e4b` +
   candidate patches 01..19 + work 0008..0013; pin source/patch hashes as in
   `tools/surface_pair_package.py`). Do not substitute the different
   `stage3-phase0/mesa` checkout.
2. `git apply --check` then apply 0009 and 0010; if the candidate tree's context differs,
   rebase only the two hunks onto its `ac_darwin_budget.h` / `acd_info_memory()`.
3. Rebuild `src/amd/vulkan/libvulkan_radeon.dylib` with the recorded meson options under
   `nice -n 15`; verify `acd_info_memory` has no `reserved[3]` branch and `acd_bo_free`
   clears the table before `acd_kext_bo_free` (and the dup branch frees the kernel BO),
   and that the `radv_darwin_surf_share_*` / scanout exports are intact.
4. Code-sign with the existing identity, then stage and validate in a separate directory
   (never overwrite or `codesign` the live `NVMTLDriver.bundle` / dylib in place; atomically
   swap with `renamex_np(..., RENAME_SWAP)`), regenerate `NMTrustList.kext` via
   `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext`, rebuild AuxKC preserving
   all existing kexts, and write `nvrm610.conf` strictly in-place. Keep rollback scripts
   and backups; owner approval and the hardware safety gate still apply.

## 7. Limits

- CPU/offline verification only; no GPU/VCN execution or hardware acceptance is claimed.
- The dry-run dylib is not a drop-in replacement for the live `CA6BCA4B` artifact because
  its base checkout lacks the candidate/surf-share patch series.
- No live file, kext, EFI, NVRAM, SIP or AMFI state was changed by this work.
