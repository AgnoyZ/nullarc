# Installing nullarc (`v0.4.0`)

**English** · [Русский (upstream Build 34 reference)](INSTALL_RU.md)

`nullarc` runs inside the macOS kernel and WindowServer. Always keep a recovery path before changing boot kexts or AuxKC: a backup copy of your working `EFI` folder on a bootable USB drive, plus timestamped backups of `/Library/Extensions` and `/Library/KernelCollections/AuxiliaryKernelExtensions.kc`.

## Requirements

| | |
|---|---|
| **GPU** | AMD Radeon 780M (Phoenix / Hawk Point, `gfx1103`, PCI `1002:15bf` / `1002:1900`). Verified live baseline: **ThinkBook 16 G6 AHP** (Ryzen 7 8845H, 2560×1600 120 Hz eDP). |
| **macOS** | macOS Tahoe 26.7.2 (`25G332`), booting via OpenCore. |
| **OpenCore** | Working base configuration (Lilu 1.7.3+, VirtualSMC, etc. — see [`hardware/REQUIRED_KEXTS.md`](../hardware/REQUIRED_KEXTS.md)). Live ThinkBook EFI repo: `AgnoyZ/thinkbook-16-g6-ahp-hackintosh`. |
| **Release** | `nullarc-v0.4.0-macos26-x86_64.tar.gz` and `SHA256SUMS.txt` from **[AgnoyZ/nullarc Releases](https://github.com/AgnoyZ/nullarc/releases)**. Verify with `shasum -a 256 -c SHA256SUMS.txt`. |

## 1. OpenCore & Strict AMFI (`NMTrust.kext`)

As of **`v0.4.0`**, nullarc runs with **strict macOS AMFI and Library Validation enabled** via `NMTrust.kext` (a Lilu plugin) + AuxKC `NMTrustList.kext`. You do **not** need `AMFIPass.kext`, `amfi=0x80`, `amfi_get_out_of_my_way=0x1`, or `-amfipassbeta`.

1. Copy these kexts from the `v0.4.0` archive into `EFI/OC/Kexts/`:
   - `NMTrust.kext` (place **after** `Lilu.kext` in `Kernel → Add`)
   - `PhxBringup.kext` (v2, `kKextBuild=36`, `MinKernel` `25.0.0`)
   - `PhxCPPC.kext` (optional Zen 4 CPU power/EPP control)
2. In `EFI/OC/config.plist`:
   - **Kernel → Add**: enable `NMTrust.kext` (after `Lilu.kext`) and `PhxBringup.kext`. Disable/remove `AMFIPass.kext`.
   - **NVRAM → Add → `7C436110-AB2A-4BBB-A880-FE41995C9F82`**:
     - `boot-args`: remove `amfi=0x80`, `amfi_get_out_of_my_way=0x1`, and `-amfipassbeta`. Keep `phxdebug=1 phx780m=1 phx_uma_vram=2` (plus your platform args such as `alcid=...`).
     - `csr-active-config`: `7F080000` (required for AuxKC and `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU` deployment).
     - List both keys under `NVRAM → Delete` so updated values take effect.
   - **Misc → Security → `SecureBootModel`**: `Disabled`.
3. Validate with `ocvalidate` (must report 0 issues).

> [!NOTE]
> **Why `phxdebug=1` is still required**: Boot-time GPU queue initialization (`mesboot`) invokes root-only `PhxBringup` debug selectors (`102`, `108–112`) that are gated by both UID 0 and `phxdebug=1`. Removing `phxdebug=1` before MES bring-up moves in-kernel will prevent the 780M from initializing at boot.

> [!IMPORTANT]
> **v2 `boot_args_sha256` sealing contract**: On hosts running the `phx-v2` startup gate (`/Users/Shared/phx-v2/startup/phx_v2_startup.py`), both `startup-config.m2.json` and `startup-config.trial.json` seal the SHA-256 digest of `boot-args` (`0600 root:wheel`). Whenever you change OpenCore `boot-args`, update `boot_args_sha256` in both files before rebooting, or `phx_v2_startup.py` will fail closed (`hidpi-contract-digest-mismatch`) and fall back to the firmware framebuffer.

## 2. Userspace Drivers (`PhxGPU`), `NMTrustList.kext` & AuxKC

The Metal plugin, Mesa RADV, and VCN VideoToolbox plugin live under a root-owned Data-volume firmlink path (required by macOS sandboxed GPU processes such as Safari/WebKit):

| Component | Target Path |
|---|---|
| Metal plugin + embedded `libnmxvt.dylib` / `libnvencvt.dylib` | `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle` (symlinked at `/Library/GPUBundles/NVMTLDriver.bundle`) |
| Mesa RADV, Vulkan loader, `libphxvcnvt.dylib`, `nvrm610.conf` | `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/` (symlinked at `/Library/GPUBundles/nvmtl`) |
| Display / IOAccelerator kext | `/Library/Extensions/PhxAccel.kext` (in AuxKC) |
| CDHash allow-list codeless kext | `/Library/Extensions/NMTrustList.kext` (in AuxKC) |
| Active v2 LaunchDaemons | `/Library/LaunchDaemons/local.phxv2startup.plist`, `local.nullarc.phx-{zerocopy,power-tune,vcn,m2-rearm}.plist` |
| Upgrade/OTA guards (one-shot) | `/Library/LaunchDaemons/local.nullarc.{bootguard,lastgood}.plist`, `/Library/Application Support/NullArc/phx-{bootguard,lastgood}.sh` |
| OTA self-heal hook (one-shot) | `/Library/LaunchDaemons/local.nullarc.ota-finish.plist`, `/Library/Application Support/NullArc/phx-ota-finish.sh` |
| Runtime scripts & VCN firmware | `/Library/Application Support/Nullarc/{phx-zerocopy.sh,phx-power-tune.sh,phx-vcn.sh,phx-m2-rearm.sh,phx-vcnstage,vcn_4_0_2.bin}` |

### Critical Deployment Rules

1. **Atomic `NVMTLDriver.bundle` replacement**: Never overwrite or run `codesign` in place on the active `/System/.../NVMTLDriver.bundle` — doing so causes `WindowServer` to crash with `SIGBUS`. Always stage, sign (`codesign --force --sign -`), verify (`codesign --verify --deep --strict`), and swap with a single `renamex_np(..., RENAME_SWAP)` syscall.
2. **In-place `nvrm610.conf` edits**: `/Library/GPUBundles/nvmtl/nvrm610.conf` is hardlinked with `PhxGPU/nvmtl/nvrm610.conf`. Always write in place (`cat new.conf > nvrm610.conf`) so the inode stays unchanged. Key `v0.4.0` flags:
   - `NVMTL_COMPUTE_WAVE_SIZE=32` (mandatory RDNA3 Wave32 safety interlock; auto-injects `RADV_PERFTEST=cswave32`)
   - `NVMTL_ALLOW_NN=Preview,qlmanage,QuickLookUIService` (scoped neural-network allow-list; never enable unpinned Wave64 NN)
   - `NVMTL_PHX_SURFSHARE=1` (HiDPI scaled zero-copy surface sharing)
   - `NVMTL_VCNVT=1` and `NVMTL_VCN_VT=1` (zero-`dlopen` VideoToolbox VCN 4.0.2 registration for GUI apps; `WindowServer` is strictly excluded)
3. **Regenerate `NMTrustList.kext` and rebuild AuxKC**: After installing or re-signing any driver binary under `PhxGPU`, regenerate `/Library/Extensions/NMTrustList.kext` so every live CDHash is allow-listed, then rebuild AuxKC preserving `PhxAccel.kext`, `NMTrustList.kext`, and (if present) `AppleHDA.kext`:
   ```sh
   python3 tools/security/gen-cdhash-manifest.py \
     --emit-trust-list-kext /path/to/staged/NMTrustList.kext
   ```
   Verify `kmutil inspect -a x86_64 -A /Library/KernelCollections/AuxiliaryKernelExtensions.kc` lists `com.luuumi.PhxAccel` and `com.nullarc.NMTrustList` before rebooting.

## 3. Post-Boot Verification

After rebooting into the 780M desktop:

```sh
# 1. Verify strict AMFI + loaded kexts (no AMFIPass, no amfi=0x80)
nvram boot-args
kextstat | grep -iE 'Lilu|NMTrust|PhxBringup|PhxAccel|PhxCPPC'

# 2. Verify NMTrust routing & CDHash allow-list
sysctl debug.nmtrust_routed debug.nmtrust_hashes debug.nmtrust_allowed debug.nmtrust_elsewhere
# Expect: routed=2, hashes>=7, allowed>0, elsewhere=0

# 3. Verify zero-copy, async flip, hardware cursor, VCN, and 0 faults
sysctl debug.phxfb_zerocopy debug.phxfb_zc_async debug.phxfb_hwcursor debug.phx_vcn_vt
sysctl debug.phx_hang_kills debug.phx_soft_resets debug.phx_uma_vram_faults debug.phxfb_zc_faults debug.phx_pm_errors
# Expect all fault/reset/error counters = 0

# 4. Verify v2 build identity & UMA pool
ioreg -r -w0 -c PhxBringup | grep -E 'phx-build|phx-stage|phx-uma-full-bytes|phx-vcn-fw-loaded'
```

Optional 10-bit SDR (`ARGB2101010`) can be enabled live without rebooting (default is off):
```sh
sudo sysctl -w debug.phxfb_10bit=1
```

## 4. Kill Switches & Recovery

Every runtime feature daemon checks an independent kill-switch file under `/Users/Shared/gpu/` before activating:

| Kill Switch File | Effect |
|---|---|
| `/Users/Shared/gpu/phxzc-off` | Disables DCN zero-copy scan-out |
| `/Users/Shared/gpu/phxzc-async-off` | Disables Layer-3 async zero-copy worker thread |
| `/Users/Shared/gpu/phxhwcursor-off` | Disables BAR0 VRAM hardware cursor |
| `/Users/Shared/gpu/phxpm-off` | Disables GPU PM (`cg=1`, `mode=1`) and `PhxCPPC` tuning |
| `/Users/Shared/gpu/phxvcn-off` | Disables VCN 4.0.2 firmware staging and VideoToolbox hardware path |
| `/Users/Shared/gpu/phxvcn-arena-bar0` | Forces the VCN coherent arena back to the legacy 58 MiB BAR0 carve-out instead of the 128 MiB high-UMA slice |
| `/Users/Shared/gpu/phxvcn-gpuvm-off` | Forces `debug.phx_vcn_gpuvm=0`: disables the Stage 1+ dynamic per-BO VCN GPUVM path and keeps the coherent arena |
| `/Users/Shared/gpu/phxsdma-off` | Refuses the opt-in boot-time SDMA0 unhalt (`PHX_SDMA_UNHALT=1`) |
| `/Users/Shared/gpu/phxgfxoff-off` | Refuses the opt-in boot-time GFXOFF gate (`PHX_GFXOFF=1`) |
| `/Users/Shared/gpu/phx-off` | Emergency GPU-disable switch written by `phx-bootguard.sh` on a crash loop and by `ota-prepare --park`; removed by successful `ota-finish`/`ota-cancel` |
| `/Users/Shared/gpu/phxboot-off` | Pre-OTA boot guard switch written alongside `phx-off` by `ota-prepare --park`; removed by successful `ota-finish`/`ota-cancel` |

- **Boot-loop protection**: `phx-vcn.sh` uses `/var/db/phxvcn.pending`, `phx-power-tune.sh` writes `/var/db/phxgfxoff.pending` before any opt-in SDMA0/GFXOFF write and clears it only after a 60 s healthy settle, and `phx-v2` startup tracks pending/fault states to fall back to the firmware framebuffer automatically if bring-up or WindowServer fails repeatedly.  `upgrade` also arms the one-shot `phx-bootguard.sh` + `phx-lastgood.sh` pair: bootguard waits for a stable 45 s WindowServer and healthy `debug.phx*` counters, writes `/private/var/db/nullarc-installer/boot-ok`, and on a crash loop arms `phx-off` plus `lastgood-trigger`; lastgood restores the verified pre-upgrade backup via `nullarc-ctl rollback`, records `lastgood-restored.json`, removes its own plist/script, and reboots once.  See [`SEAMLESS-UPGRADE-AND-OTA.md`](SEAMLESS-UPGRADE-AND-OTA.md) for options (`--no-guards`, `--no-lastgood`, `--sync-kext-policy`).  `upgrade` also preserves marked user settings in `nvrm610.conf`, existing `app-profiles.conf`, safe shader caches, and updates approved `KextPolicy` history rows for the new CDHashes in one reboot.
- **Minimal-SIP trial and GFXOFF/SDMA0 soak runbook**: see [`docs/SIP-MINIMAL-AND-GFXOFF-SOAK.md`](SIP-MINIMAL-AND-GFXOFF-SOAK.md).
- **macOS minor OTA updates**: A macOS point update can wipe `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU`. Before updating, run `sudo tools/nullarc-ctl.sh ota-prepare --efi-device disk0s1 [--park]`; it refreshes the verified `PhxGPU` snapshot, records macOS/EFI/boot-args/AuxKC state in `/private/var/db/nullarc-installer/ota-pending.json`, and installs the one-shot `local.nullarc.ota-finish` hook. After the update, `ota-finish` (automatic via the hook, or `sudo tools/nullarc-ctl.sh ota-finish [--dry-run] [--sync-boot-args-digest] [--auto-reboot]`) restores `PhxGPU`, regenerates `NMTrustList.kext`, rebuilds AuxKC preserving existing third-party kexts, checks/resyncs the sealed startup `boot_args_sha256`, and bounds retries to 3.  `ota-status` is read-only and `ota-cancel` disarms/undoes `--park`.  Keep a recovery copy of the `v0.4.0` archive and EFI as well.
- **Emergency EFI fallback**: Boot from your backup USB EFI (with `PhxBringup.kext` and `NMTrust.kext` disabled) or run the rollback script generated during deployment.

## 5. Not Part of nullarc

- **Audio**: macOS Tahoe requires `AppleHDA.kext` restoration (e.g. via OCLP) alongside `AppleALC`; nullarc does not redistribute Apple binaries.
- **Wi-Fi / Bluetooth / Battery**: Handled by standard hackintosh kexts (e.g. `ForbiddenItlwm` + `BTLEAdvFixup` on Intel AX210, `VirtualSMC` / `SMCBatteryManager`). See [`hardware/REQUIRED_KEXTS.md`](../hardware/REQUIRED_KEXTS.md).
