# NullArc Hardware Compatibility List (HCL)

> **Scope & Accuracy Notice:** This HCL separates **live-hardware-verified** platforms from **experimental** and **planned** SKUs. Offline simulation or mock unit tests never promote a SKU to *Verified*. All hardware identifiers in this document are public PCI/CPU/EDID class identifiers; no serial numbers, personal UUIDs, ROM dumps, or host-private paths are included.

---

## 1. Support Tier Definitions

| Tier | Meaning |
|---|---|
| **Verified (Tier 1)** | Live-booted on macOS Tahoe 26 (`Darwin 25`, `x86_64`) with WindowServer Metal compositing, DCN Layer-3 async zero-copy scan-out, VCN 4.0.2 VideoToolbox decode/encode, strict AMFI (`NMTrust.kext`), and zero fault/reset soak evidence. |
| **Experimental (Tier 2)** | Architecture/PCI profile and topology plumbing exist in source (`src/common/phx_hw_profiles.c`, `src/amd/phx_topology.h`), or partial diagnostic bring-up has occurred, but full live macOS desktop acceptance is incomplete or requires per-host bring-up validation. |
| **Planned (Tier 3)** | Cataloged in `src/common/phx_hw_profiles.c` with IP versions documented, but requires Phase 2/3 register/firmware/SMU/DCN/VCN work before hardware testing. Currently **fail-closed** (`UNSUPPORTED` / `PLANNED`). |
| **Unsupported** | Non-RDNA 3/3.5 GPUs (e.g., Vega, RDNA 1/2, NVIDIA, Intel) or dGPUs with 256 MiB Small-BAR (Resizable BAR disabled). |

---

## 2. Verified Reference Platforms (Tier 1)

| Machine / Board | APU / CPU | GPU (PCI ID / Target) | Panel / Display | Verified macOS Baseline | Status & Key Notes |
|---|---|---|---|---|---|
| **Lenovo ThinkBook 16 G6+ AHP** | AMD Ryzen 7 8845H (Hawk Point, Zen 4, Family `0x19` Model `0x75`) | **Radeon 780M** (`0x1002:0x1900`, `gfx1103`, 12 CUs, GC `11.0.1`, DCN `3.1.4`, VCN `4.0.2`, SMU `13.0.4`) | 2560×1600 @ 120 Hz eDP (HiDPI 1440×900 / 2880×1800 backing, 10-bit SDR opt-in, DRR 60/120 Hz) | macOS Tahoe 26.x (`Darwin 25`) via OpenCore + `NMTrust.kext` | **Primary Verified Baseline.** Full Metal desktop, Layer-3 async zero-copy, BAR0 VRAM HW cursor, VCN 4.0.2 H.264/HEVC/VP9/AV1 decode + H.264/HEVC encode, `SMCPhxSensor.kext`. Apply ThinkBook EC STAPM cliff mitigation (`CPPC_MAX=160`, `CPPC_EPP=160`) to prevent 50 W EC throttling. |
| **Phoenix1 Reference Mini-PC / Laptop (780M)** | AMD Ryzen 7 7840HS / 7840U / 7940HS (Phoenix1, Zen 4, Family `0x19` Model `0x74`) | **Radeon 780M** (`0x1002:0x15bf`, `gfx1103`, 12 CUs, GC `11.0.1`, DCN `3.1.4`, VCN `4.0.2`, SMU `13.0.4`) | eDP / GOP-initialized panel | macOS Tahoe 26.x (`Darwin 25`) | **Architecture-Matched (`SUPPORTED` in profile registry).** Shares identical `gc_11_0_1` / `psp_13_0_4` / `sdma_6_0_1` / `vcn_4_0_2` firmware and SMU 13.0.4 mailbox layout with Hawk Point `0x1900`. Non-ThinkBook hosts default to generic `CPPC_MAX=-2`, `CPPC_EPP=128`. Note: verify `PhxHardwarePolicy` / startup device allow-list matches `0x15bf` on your release build. |

---

## 3. Experimental & Planned RDNA 3 / RDNA 3.5 GPU Matrix

| GPU Marketing Name | Codename / Family | PCI ID (`0x1002:...`) | LLVM / ISA Target | IP Versions (GC / DCN / VCN / SMU) | Tier | Current Status & Gaps |
|---|---|---|---|---|---|---|
| **Radeon 780M** | Hawk Point | `0x1900` | `gfx1103` | `11.0.1` / `3.1.4` / `4.0.2` / `13.0.4` | **Verified** | Primary live-verified baseline (`kKextBuild=36`). |
| **Radeon 780M** | Phoenix1 | `0x15bf` | `gfx1103` | `11.0.1` / `3.1.4` / `4.0.2` / `13.0.4` | **Verified / Supported** | Same silicon/firmware set as Hawk Point; check panel EDID/DML timing on non-2560×1600 panels. |
| **Radeon 760M** (8 CU) | Phoenix1 / Hawk Point | `0x15bf`, `0x1900` (SKU-specific rev/subsys, e.g. `103c:8c6a` rev `0xca`) | `gfx1103` | `11.0.1` / `3.1.4` / `4.0.2` / `13.0.4` | **Experimental** | Diagnostic topology selector 30 and RADV 8-CU mapping implemented (`docs/760M_STATUS.md`); requires Phase 2 IP Discovery CU harvesting for non-HP OEM subsystems before full acceleration enablement. |
| **Radeon 740M** (4 CU) | Phoenix2 / Hawk Point 2 | `0x15c8`, `0x1901` | `gfx1103` | `11.0.4` / `3.1.4` / `4.0.2` / `13.0.11` | **Experimental** | Requires `gc_11_0_4_*.bin` / `psp_13_0_11_*.bin` firmware staging and `SMU 13.0.11` (`MP1 BASE_IDX 0`) mailbox wiring (Phase 2). |
| **Radeon 890M / 880M** | Strix Point (Zen 5, RDNA 3.5) | `0x150e` | `gfx1150` | `11.5.0` / `3.5.0` / `4.0.5` / `14.0.0` | **Planned** | Needs PSP 14.0.x, SMU 14.0.x, DCN 3.5.x, VCN 4.0.5, `gfx1150` ISA/Stage-3 JIT, and Zen 5 (`Family 0x1A`) SMN table in `SMCPhxSensor` (Phase 3). |
| **Radeon 8060S / 8050S** | Strix Halo (Zen 5, RDNA 3.5) | `0x1586` | `gfx1151` | `11.5.1` / `3.5.1` / `4.0.5` / `14.0.0` | **Planned** | Same Phase 3 RDNA 3.5 prerequisites as Strix Point plus high-CU/memory-channel topology. |
| **Radeon 860M / 840M** | Krackan Point (Zen 5, RDNA 3.5) | `0x1114` | `gfx1152` | `11.5.2` / `3.5.0` / `4.0.5` / `14.0.1` | **Planned** | Same Phase 3 RDNA 3.5 prerequisites. |
| **Radeon RX 7900 XTX / XT / GRE** | Navi 31 (dGPU, RDNA 3) | `0x744c` | `gfx1100` | `11.0.0` / `3.2.0` / `4.0.0` / `13.0.0` | **Planned** | Requires **Resizable BAR enabled** in BIOS, dedicated-VRAM manager (no UMA alias), dGPU SMU 13.0.0, DCN 3.2.0 external DP/HDMI hotplug, and dual-instance VCN 4.0.0 (Phase 3). |
| **Radeon RX 7800 XT / 7700 XT** | Navi 32 (dGPU, RDNA 3) | `0x747e` | `gfx1101` | `11.0.3` / `3.2.0` / `4.0.0` / `13.0.10` | **Planned** | Same Phase 3 dGPU prerequisites as Navi 31 (`SMU 13.0.10`). |
| **Radeon RX 7600 / XT / 7600M** | Navi 33 (dGPU, RDNA 3) | `0x7480` | `gfx1102` | `11.0.2` / `3.2.1` / `4.0.4` / `13.0.7` | **Planned** | Same Phase 3 dGPU prerequisites (`SMU 13.0.7`, `DCN 3.2.1`, `VCN 4.0.4`). |

---

## 4. BIOS UMA VRAM Carveout Matrix (APUs)

NullArc maps the BIOS UMA carveout + high-UMA pool dynamically in `src/common/phx_vram_policy.c`. On Radeon 780M laptops with adjustable BIOS UMA Frame Buffer Size, use the table below to choose the optimal setting:

| BIOS UMA Size | Policy Tier | BAR0 Visible Aperture | High-UMA Pool | VCN 4.0.2 Arena Strategy | Recommended Host RAM | Recommendation & Caveats |
|---|---|---|---|---|---|---|
| **< 256 MiB** | Fail-closed (`ERR_VRAM_TOO_SMALL`) | — | No | Refused | Any | **Not supported.** Increase BIOS UMA size to at least 512 MiB (2 GiB+ recommended). |
| **512 MiB** | `APU_512M` | 256 MiB | Yes (limited) | `BAR0_58M_FALLBACK` (58 MiB at `0x0C600000`) + `vcn_gpuvm_preferred=true` | 16–32 GiB | **Works with constraints.** Tight headroom for 4K HEVC Main10 decode or heavy Metal textures; enable `debug.phx_vcn_gpuvm=1` when validated, or raise BIOS UMA to 2 GiB+. Wired budget capped conservatively (3 GiB). |
| **1 GiB** | `APU_1G` | 256 MiB | Yes | `UMA_64M` (64 MiB high-UMA slice) | 16–32 GiB | **Usable minimum for general desktop.** Comfortable for 1080p/1440p Metal + VCN decode; 4K 10-bit streams may still prefer dynamic GPUVM. |
| **2 GiB** | `APU_2G` | 256 MiB | Yes | `UMA_128M` (128 MiB high-UMA slice) | 16–32 GiB | **Recommended for 16 GiB RAM systems.** Full 128 MiB coherent VCN arena + balanced wired RAM cap (6 GiB on 32 GiB RAM). |
| **4 GiB** | `APU_4G_PLUS` | 256 MiB | Yes (full 4 GiB UMA pool) | `UMA_128M` (128 MiB high-UMA slice) | 32–64 GiB | **Recommended for 32 GiB+ RAM systems (Verified ThinkBook baseline with `phx_uma_vram=2`).** Best headroom for HiDPI WindowServer compositing, 4K VCN decode/encode, and Metal compute/games. |

> **dGPU Note (Planned Phase 3):** Discrete RX 7000 GPUs require **Above 4G Decoding** and **Resizable BAR** enabled in BIOS (`DGPU_REBAR`). Small-BAR (256 MiB aperture on an 8–24 GiB dGPU) fails closed (`ERR_SMALL_BAR_DGPU`).

---

## 5. Companion Hardware & Firmware Prerequisites

NullArc covers GPU bring-up, Metal/Vulkan translation, display compositing, VCN video, and AMD Zen 3/4 CPU telemetry (`SMCPhxSensor.kext`). Platform peripherals remain the responsibility of standard OpenCore kexts:

- **Bootloader & Core Kexts:** OpenCore with `Lilu.kext` (1.7.3+), `VirtualSMC.kext`, `NMTrust.kext` (loaded **after** `Lilu.kext`), `PhxBringup.kext` (`kKextBuild=36`), and optional `PhxCPPC.kext` / `SMCPhxSensor.kext`.
- **AMFI / Security:** Strict macOS AMFI and Library Validation stay **enabled** via `NMTrust.kext` + AuxKC `NMTrustList.kext`. Do **not** mix `AMFIPass.kext`, `amfi=0x80`, or `amfi_get_out_of_my_way=0x1` on `v0.4.0+` strict-AMFI deployments.
- **Required Boot-Args (current baseline):** Keep `phxdebug=1` in OpenCore `boot-args` until userspace `mesboot` selectors `102` and `108–112` finish migrating in-kernel, and keep `boot_args_sha256` synchronized in `/Users/Shared/phx-v2/startup/startup-config.{m2,trial}.json`.
- **Audio / Wi-Fi / Battery:** Handled outside NullArc (e.g., `AppleALC` + restored `AppleHDA.kext` on Tahoe, Intel/Broadcom Wi-Fi kexts, `SMCBatteryManager`).

---

## 6. Troubleshooting FAQ

### Q1: Boot hangs on a black screen or WindowServer crash-loops after an update
1. Boot into **macOS Recovery** (from OpenCore picker) and open **Terminal**.
2. Run the zero-dependency rescue script in **dry-run** first, then **apply** safe mode:
   ```sh
   sh /Volumes/"Macintosh HD"/path/to/tools/recovery-rescue.sh --safe-mode --dry-run
   sh /Volumes/"Macintosh HD"/path/to/tools/recovery-rescue.sh --safe-mode --apply
   ```
   This writes all NullArc kill-switches (`phxzc-off`, `phxzc-async-off`, `phxhwcursor-off`, `phxpm-off`, `phxvcn-off`, `phxvcn-gpuvm-off`, `phxgfxoff-off`, `phx-off`) and reversibly renames non-essential NullArc LaunchDaemons (`*.disabled-rescue`) without deleting any user data.
3. Alternatively, restore a verified pre-update snapshot from `/private/var/db/nullarc-*`:
   ```sh
   sh tools/recovery-rescue.sh --restore-backup --dry-run
   sh tools/recovery-rescue.sh --restore-backup --apply
   ```
4. If OpenCore `PhxBringup.kext` or `config.plist` on the ESP was damaged, restore EFI cleanly (handles spaces in volume names like `NO NAME`):
   ```sh
   sh tools/recovery-rescue.sh --restore-efi disk0s1 --backup-dir /path/to/efi-backup --apply
   ```

### Q2: `phx_v2_startup.py` refuses to start with `hidpi-contract-digest-mismatch`
- You edited OpenCore `boot-args` without updating the sealed `boot_args_sha256` in `/Users/Shared/phx-v2/startup/startup-config.{m2,trial}.json`.
- Preview and reseal safely with `sudo tools/nullarc-ctl.sh reseal --dry-run` followed by `--apply`, or verify `nvram boot-args` matches the expected canonical string.

### Q3: WindowServer crashed with `SIGBUS` when updating `NVMTLDriver.bundle`
- Never overwrite or run `codesign --force` in place on the live `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle`.
- Stage the new bundle alongside it, sign and verify (`codesign --verify --deep --strict`), atomically swap with `renamex_np(..., RENAME_SWAP)`, regenerate `NMTrustList.kext` via `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext`, and rebuild AuxKC preserving all 5 required kexts.

### Q4: Metal apps fail to load `NVMTLDriver.bundle` under strict AMFI
- Check `sysctl debug.nmtrust_routed debug.nmtrust_hashes debug.nmtrust_allowed debug.nmtrust_elsewhere`.
- If `debug.nmtrust_routed != 2`, verify `NMTrust.kext` is enabled **after** `Lilu.kext` in OpenCore `config.plist` and you are booting macOS Tahoe 26 (`Darwin 25`).
- If `debug.nmtrust_hashes == 0` or a newly re-signed binary is rejected, `NMTrustList.kext` in AuxKC has stale CDHashes. Regenerate `NMTrustList.kext` and rebuild AuxKC, confirming `com.nullarc.NMTrustList` and `com.luuumi.PhxAccel` appear in `kmutil inspect`.

### Q5: Compute / MPS / Preview / QuickLook hangs on Radeon 780M
- Verify the mandatory RDNA 3 **Wave32 compute interlock** in `/Library/GPUBundles/nvmtl/nvrm610.conf`:
  - `NVMTL_COMPUTE_WAVE_SIZE=32`
  - `RADV_PERFTEST` includes `cswave32`
  - `NVMTL_ALLOW_NN` lists exact bounded process names only (e.g., `Preview,qlmanage,QuickLookUIService`; **never** `1`, `all`, or `*`).
- Always edit `nvrm610.conf` **in place** (`cat new.conf > nvrm610.conf`) so its hardlink inode stays shared between `/Library/GPUBundles/nvmtl/nvrm610.conf` and `PhxGPU/nvmtl/nvrm610.conf`.

### Q6: After a macOS 26.x point update, GPU acceleration is gone
- macOS OTA updates can wipe `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU` and reset AuxKC.
- Before updating, run `sudo tools/nullarc-ctl.sh ota-prepare --efi-device disk0s1 --park`. After the update, `local.nullarc.ota-finish` (or manual `sudo tools/nullarc-ctl.sh ota-finish --dry-run` / `--apply`) restores `PhxGPU`, regenerates `NMTrustList.kext`, and rebuilds AuxKC.

### Q7: ThinkBook 16 G6+ AHP drops to ~17–24 W / 545 MHz under sustained load
- The ThinkBook embedded controller enforces a 50 W STAPM cliff when unconstrained CPU boost spikes past ~64 W.
- Ensure `local.nullarc.phx-power-tune` is active with `CPPC_MAX=160` and `CPPC_EPP=160` (see `docs/SMU13-POWER-LEVELING.md`).

---

## 7. Contributing New Hardware Reports

Before opening an HCL report for a new RDNA 3 / 3.5 machine, run the read-only offline probe and attach its sanitized JSON output (strip any personal paths or serials):

```sh
python3 -B tools/nullarc_probe_hw.py --detect --json
```

Include:
1. Laptop/motherboard model, BIOS version, and BIOS UMA VRAM setting.
2. CPU model and GPU PCI Vendor/Device/Revision/Subsystem IDs (`ioreg -rn IOPCIDevice`).
3. Panel native resolution, refresh rate, and whether EDID reports physical `mm` dimensions.
4. Exact macOS version (`sw_vers`) and NullArc release tag (`MANIFEST.txt` SHA-256).
