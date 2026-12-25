<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/brand/nullarc-logo-dark.svg">
  <img src="assets/brand/nullarc-logo-light.svg" alt="nullarc" width="420">
</picture>

<p>
  <strong>Full RDNA 3 (AMD Radeon 780M / <code>gfx1103</code>) Graphics Stack for macOS Tahoe 26</strong><br>
  In-kernel v2 bring-up · DCN 3.1.4 120 Hz zero-copy display · Metal over RADV &amp; Native GFX11 (AIR → NIR → ACO)<br>
  VCN 4.0.2 VideoToolbox hardware decode/encode · Zen 4 SMC sensors · Strict macOS AMFI retention
</p>

<p>
  <a href="https://github.com/AgnoyZ/nullarc/releases/latest"><img alt="Latest Release" src="https://img.shields.io/github/v/release/AgnoyZ/nullarc?color=00B894&label=release"></a>
  <a href="https://github.com/AgnoyZ/nullarc/actions/workflows/ci.yml"><img alt="Offline CI" src="https://github.com/AgnoyZ/nullarc/actions/workflows/ci.yml/badge.svg"></a>
  <a href="https://github.com/AgnoyZ/nullarc/actions/workflows/offline-gates.yml"><img alt="Offline Gates" src="https://github.com/AgnoyZ/nullarc/actions/workflows/offline-gates.yml/badge.svg"></a>
  <img alt="macOS Tahoe 26" src="https://img.shields.io/badge/macOS-Tahoe%2026-0B0D12?logo=apple&logoColor=white">
  <img alt="Radeon 780M gfx1103" src="https://img.shields.io/badge/GPU-Radeon%20780M%20%C2%B7%20gfx1103-FF3D2E?logo=amd&logoColor=white">
  <img alt="Metal Dual-Path" src="https://img.shields.io/badge/Metal-RADV%20%2B%20Native%20GFX11-7C5CFF">
  <img alt="Strict AMFI" src="https://img.shields.io/badge/Security-Strict%20AMFI%20%C2%B7%20SIP%200x803-1C2131">
  <a href="LICENSE"><img alt="License" src="https://img.shields.io/badge/license-multi-FF2D87"></a>
</p>

<p>
  <a href="#highlights">Highlights</a> ·
  <a href="#feature-status">Status</a> ·
  <a href="#architecture">Architecture</a> ·
  <a href="#hardware-compatibility">Hardware</a> ·
  <a href="#quick-start">Quick Start</a> ·
  <a href="#building--offline-testing">Build &amp; Test</a> ·
  <a href="#documentation">Docs</a> ·
  <a href="#roadmap">Roadmap</a> ·
  <a href="https://github.com/AgnoyZ/nullarc/releases">Releases</a>
</p>

<p>
  <b>English</b> · <a href="README_ZH.md">简体中文</a> · <a href="README_RU.md">Русский (upstream)</a>
</p>

</div>

---

## Highlights

- **120 Hz Metal Desktop & Zero-Copy Scan-Out** — WindowServer composites on the Radeon 780M over DCN 3.1.4 with Layer-3 asynchronous zero-copy flipping, HiDPI `SurfaceShare`, BAR0 128 KiB physical VRAM double-buffered hardware cursor, opt-in 10-bit SDR (`ARGB2101010`), and exact eDP backlight state recovery.
- **Dual-Path Metal Execution: Mesa RADV + Native GFX11** — Ships a production Metal-over-Vulkan (Mesa RADV) path with hardware ray tracing (`512/512` hits), persistent verified shader caches, and per-app sync profiles alongside an opt-in **Native GFX11 PM4 + AIR → NIR → ACO** backend (`libnullarc_air_nir.dylib`) that runs compute, mixed Render+Blit CBs, same-CB multi-pass RTT, windowed present, and **10/10 native (0 RADV fallbacks)** on the Wave 17/18B graphics coverage matrix.
- **VCN 4.0.2 VideoToolbox Hardware Media** — Hardware decode (H.264, HEVC 8-bit & Main10 P010, 1080p AV1) and hardware encode (H.264, HEVC 8-bit & Main10 P010) on a 128 MiB high-UMA coherent arena (with opt-in dynamic GPUVM BO support) and zero-`dlopen` GUI auto-injection (WindowServer excluded).
- **Zero-`phxdebug=1` In-Kernel Boot & Strict macOS AMFI** — PSP firmware staging and MES/KIQ bring-up run inside `PhxBringup.kext` (`kKextBuild=36`, selectors 128/129) under minimal runtime SIP (`0x803`), while `NMTrust.kext` + AuxKC `NMTrustList.kext` enforce CDHash + root-owned path allow-listing with **no `AMFIPass.kext` and no `amfi=0x80`**.
- **Zen 4 Thermals, Power & Kernel Observability** — `SMCPhxSensor.kext` exposes 26 read-only AppleSMC keys with zero `wrmsr`; `PhxBringup` provides a 12 KiB root-only in-kernel log ring (`phx_log_dump`) and SMU 13.0.4 STAPM/STT telemetry; `PhxCPPC.kext` adds OEM DYTC performance tuning.
- **Safe Atomic Operations & 79-Suite Offline CI** — `tools/nullarc-ctl` defaults to `--dry-run`, swaps live Metal bundles atomically via `renamex_np(RENAME_SWAP)`, guards the 5-kext AuxKC set, and ships alongside a 79-suite deterministic CPU-only offline CI runner and privacy/PII linter.

---

## Feature Status

| Subsystem | Status | Verified Capabilities & Boundaries |
|---|---|---|
| **In-Kernel Boot & Security** | ✅ Live-Verified | Zero-`phxdebug=1` PSP/MES bring-up (`kKextBuild=36`), sealed `boot_args_sha256`, minimal SIP `0x803`, strict AMFI (`NMTrust` + `NMTrustList`). |
| **DCN 3.1.4 120 Hz Display** | ✅ Live-Verified | Layer-3 async zero-copy scan-out, scaled HiDPI `SurfaceShare`, BAR0 128 KiB VRAM HW cursor, backlight recovery, opt-in 10-bit SDR (`debug.phxfb_10bit`). |
| **Metal over Mesa RADV** | ✅ Live-Verified | Daily desktop & 3D apps, verified `NVC1`/`ag1`/`vkpipe1` caches, HWRT (`VK_DESCRIPTOR_TYPE_MUTABLE_EXT`), full `4800 MiB` VRAM heap, Wave32 compute interlock, `app-profiles.conf`. |
| **Native GFX11 Compute & Blit** | 🧪 Opt-In · Live-Verified | `NVMTL_COMPUTE_BACKEND=native`: VMID-B depth-16 async pipeline, P0 zero-copy (`1.50–1.63×` vs RADV), P1 MEC indirect dispatch, P2 2D textures, P3 MEC CP-DMA blit & mixed CBs. |
| **Native GFX11 Render G2** | 🧪 Opt-In · Live-Verified | `NVMTL_RENDER_G2=1`: same-CB multi-pass RTT (default-ON under G2), real-app `135/135` native draws, MTKView `8/8` native, windowed present (`surfshare_live_end=0`), Wave 17/18B **10/10 native / 0 fallback** matrix under `FC=1 GFX_TEX_EXT=1`. |
| **Stage 3 AIR → NIR → ACO** | 🧪 Opt-In · Live-Verified | Standalone `libnullarc_air_nir.dylib` (Graphics ABI v2: 6 exports, 3 `/usr/lib` deps): compute + graphics VS/PS, tiled depth (`SW_64KB_Z_X`), multi-type `fc_matrix` bit-exact; `FC` / `GFX_TEX_EXT` remain exact-`"1"` opt-in. |
| **VCN 4.0.2 VideoToolbox** | ✅ Live-Verified | H.264 / HEVC / Main10 P010 / 1080p AV1 decode; H.264 / HEVC encode; automatic GUI injection (`NVMTL_VCNVT=1`). VP9 hits macOS x86_64 VT broker `-12906` OS boundary; B-frame encode deferred. |
| **Power, Sensors & Log Ring** | ✅ Live-Verified | `SMCPhxSensor` 1.2.1 (26 read-only SMC keys, 0 `wrmsr`), `PhxBringup` 12 KiB log ring + `phx_log_dump`, SMU 13.0.4 STAPM/STT sysctls, `PhxCPPC` 1.0.4 OEM DYTC (`DUPF`). Idle GFXOFF remains opt-in (`debug.phx_gfxoff=0`). |
| **SceneKit 1x & 4x MSAA** | 🚧 Active / Deferred | SceneKit 1x renders cleanly via RADV fallback while native blockers (2DArray `RGBA32Float` / `texture3d` guard / `PS SPI_BARYC_CNTL`) are targeted in Wave 18C; 4x MSAA stays fail-closed (`0x400`/`0x800`) until Wave 19. |
| **External Displays & S0ix** | ⏸️ Deferred | External HDMI / USB-C DP multi-head bring-up and S0ix system sleep/wake remain deferred. |

> [!NOTE]
> **Verification Contract:** Offline tests (ASan/UBSan C/C++ harnesses and Python suites) never authorize a hardware acceptance claim. Every **Live-Verified** row above is backed by real-silicon Radeon 780M acceptance runs with zero GPU faults, zero `device_lost`, and `tools/nullarc_health_check.py --strict` **8/8 PASS**.

<details>
<summary><b>Verified Reference Hardware Baseline (<code>v0.13.0</code> + <code>main</code> Wave 18B)</b></summary>

- **Reference Host:** Lenovo ThinkBook 16 G6+ AHP — AMD Ryzen 7 8845H (Hawk Point, Zen 4), **Radeon 780M** (`0x1002:0x1900`, `gfx1103`, GC 11.0.1 / DCN 3.1.4 / VCN 4.0.2 / SMU 13.0.4), 2560×1600 @ 120 Hz eDP, macOS Tahoe 26 (`Darwin 25`, `x86_64`), strict AMFI + minimal SIP `0x803`.
- **Latest Release:** [`v0.13.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.13.0) (Waves 15–18A, `02892a1e`, clean 9-CDHash release `NMTrustList.kext`, 56/56 `MANIFEST` verified).
- **Latest `main` Live Acceptance (Wave 18B, `0bde7dfc`):**
  - `NVMTLDriver.bundle` (`4220FE42`), `libnullarc_air_nir.dylib` (`E9C202C9`, 6 exports / 3 `/usr/lib` deps)
  - `PhxBringup.kext` v2 (`2B1E2E5B`, `kKextBuild=36`, 181/256 sysctl OIDs, `phx-debug=No`), `PhxAccel.kext` 0.3 (`FCEA4C07`), `NMTrust.kext` 1.0.0 (`E5E800F4`), `SMCPhxSensor.kext` 1.2.1 (`C2B91AF3`), `PhxCPPC.kext` 1.0.4 (`48ED9675`)
  - **82/82 `GATE_OK`** across 41 fault-gated live runs, **0** GPU faults / **0** `device_lost` / **0** `mem_ref_pt`, `phx_log_dump` 0 kernel errors, `nullarc_health_check.py --strict` **8/8 PASS**, offline CI **79/79 PASS**.

</details>

---

## Architecture

```mermaid
flowchart TD
  apps["macOS Apps · WindowServer · VideoToolbox"] -->|Metal| plugin["NVMTLDriver.bundle<br/>Metal-over-RADV · Native GFX11 G2/Compute · Auto VCNVT"]

  plugin -->|"Default: AIR → SPIR-V"| xlate["libnvmtl_translate.dylib"]
  xlate --> radv["Mesa RADV<br/>libvulkan_radeon.dylib"]
  radv -->|"IOKit User Client (VMID A)"| bringup

  plugin -->|"Opt-in: AIR → NIR → ACO"| airnir["libnullarc_air_nir.dylib<br/>Graphics ABI v2 (6 exports / 3 system libs)"]
  airnir -.->|"GFX11 Wave32 ISA"| plugin
  plugin -->|"Opt-in Native PM4 (VMID B)"| bringup["PhxBringup.kext (v2, kKextBuild=36)<br/>In-kernel PSP/MES · SMU13 · GPUVM · VCN 4.0.2 · Log Ring"]

  apps -->|VideoToolbox| vcnvt["libphxvcnvt.dylib<br/>H.264 · HEVC · Main10 · AV1"]
  vcnvt -->|"Coherent UMA / Dynamic GPUVM"| bringup

  plugin -->|IOAccelerator| accel["PhxAccel.kext<br/>NMXAccel · PhxAMDFB · PhxAGDC"]
  accel -->|"Layer-3 Async Zero-Copy + VRAM Cursor"| panel["eDP Panel · DCN 3.1.4 (120 Hz)"]
  bringup --> gpu[("AMD Radeon 780M (gfx1103)")]

  smc["SMCPhxSensor.kext (26 SMC keys)<br/>+ PhxCPPC.kext (OEM DYTC)"] -.->|"VirtualSMC / ACPI"| host["macOS Thermal & Power"]
  nmtrust["NMTrust.kext + NMTrustList.kext"] -.->|"Strict AMFI CDHash Allow-List"| plugin
  ops["tools/nullarc-ctl"] -.->|"doctor · diag · swap · trust-sync · OTA"| plugin
```

### Core Components

| Component | Install Location | Source | Responsibility |
|---|---|---|---|
| **`PhxBringup.kext`** (v2) | OpenCore `EFI/OC/Kexts` | [`src/phxbringup/v2`](src/phxbringup/v2), [`src/phxbringup/core`](src/phxbringup/core) | In-kernel PSP firmware staging & MES/KIQ bring-up (selectors 128/129, zero `phxdebug=1`), per-process GPUVM, 4 GiB UMA VRAM pool, CSPRNG `SurfaceShare`, SMU 13.0.4 STAPM/STT telemetry, 12 KiB root-only log ring, and VCN 4.0.2 engine (`kKextBuild=36`). |
| **`PhxAccel.kext`** (0.3) | AuxKC (`/Library/Extensions`) | [`src/phxaccel`](src/phxaccel) | `NMXAccel` IOAccelerator, `PhxAMDFB` Layer-3 async zero-copy scan-out, BAR0 128 KiB VRAM hardware cursor, dynamic 10-bit SDR toggle, backlight state machine, EDID sizing, and `PhxAGDC`. |
| **`NMTrust.kext` + `NMTrustList.kext`** | OpenCore `EFI/OC/Kexts` + AuxKC | [`src/nmtrust`](src/nmtrust) | Lilu plugin hooking `mac_file_check_library_validation` / `mac_file_check_mmap` to allow-list only verified driver CDHashes inside root-owned paths while keeping strict AMFI active system-wide. |
| **`SMCPhxSensor.kext`** (1.2.1) | OpenCore `EFI/OC/Kexts` | [`src/smcphx`](src/smcphx) | Read-only VirtualSMC sensor plugin exposing 26 Zen 4 CPU/package temperature, power, and fan keys via SMN & RAPL RDMSR (zero `wrmsr`). |
| **`PhxCPPC.kext`** (1.0.4) | OpenCore `EFI/OC/Kexts` | [`src/phxcppc`](src/phxcppc) | Bounded CPPC boost/EPP control and allow-listed OEM DYTC mode switching (`DUAP` / `DUPF` / `DUBT`). |
| **`NVMTLDriver.bundle`** | `CoreTypes/.../PhxGPU` (symlinked from `/Library/GPUBundles`) | [`src/nmplugin`](src/nmplugin) | Metal-over-RADV plugin + opt-in Native GFX11 Compute (P0–P3), Render G2 (multi-pass RTT, windowed present, mixed CBs), HWRT mutable descriptors, verified shader caches, Wave32 NN interlock, `app-profiles.conf`, and auto GUI VCNVT injection. |
| **`libnullarc_air_nir.dylib`** | `PhxGPU/nvmtl` | [`tools/stage3_air_nir_poc`](tools/stage3_air_nir_poc), [`src/nmplugin/nvmtl_air_nir_abi.h`](src/nmplugin/nvmtl_air_nir_abi.h) | Standalone opt-in Stage 3 AIR → NIR → ACO compiler (Graphics ABI v2: 6 exported C symbols, 3 `/usr/lib` dependencies) supporting GFX11 Wave32 compute and graphics VS/PS shaders. |
| **`libphxvcnvt.dylib`** | `PhxGPU/nvmtl` (embedded in bundle) | [`src/vcn`](src/vcn), [`src/vcn_plugin_bundle`](src/vcn_plugin_bundle) | VCN 4.0.2 VideoToolbox hardware decoder (H.264 / HEVC / Main10 / AV1) and encoder (H.264 / HEVC / Main10 P010). |
| **`libvulkan_radeon.dylib`** | `PhxGPU/nvmtl` | Mesa + [`mesa-patches-phoenix`](mesa-patches-phoenix) | Mesa RADV for `gfx1103` with Darwin winsys and full `DEVICE_LOCAL` VRAM heap exposure. |
| **`tools/nullarc-ctl`** | CLI / LaunchDaemons | [`tools/nullarc-ctl`](tools/nullarc-ctl), [`tools/nullarc_ctl`](tools/nullarc_ctl) | Pure Python 3 stdlib operations CLI (`preflight`, `setup`, `oc-patch`, `doctor`, `diag`, `ota-check`, `reseal`, `trust-sync`, atomic `swap`/`rollback`, `install`/`unpatch`/`repatch`, `daemon-consolidate`, `menu`). |

> `libnvmtl_translate.dylib` (Metal AIR → SPIR-V, LGPL-3.0, based on `metal2vulkan`) ships prebuilt with NullMoth's plugin. The `NVMTL` prefix comes from NullMoth — none of this is an NVIDIA driver.

---

## Hardware Compatibility

See the full **[Hardware Compatibility List (`docs/HCL.md`)](docs/HCL.md)** for PCI IDs, firmware versions, and bring-up boundaries.

| Tier | GPU / APU | PCI ID | Status |
|---|---|---|---|
| **Tier 1 · Verified** | AMD Radeon 780M (Hawk Point · Ryzen 7 8845H) | `0x1002:0x1900` (`gfx1103`) | Primary live-verified baseline on macOS Tahoe 26 (120 Hz eDP, strict AMFI, VCN 4.0.2, Native GFX11). |
| **Tier 1 · Matched** | AMD Radeon 780M (Phoenix1 · Ryzen 7 7840HS/U) | `0x1002:0x15bf` (`gfx1103`) | Architecture-matched (`GC 11.0.1 / DCN 3.1.4 / VCN 4.0.2 / SMU 13.0.4`); verify host allow-list on release build. |
| **Tier 2 / 3 · Experimental & Planned** | Radeon 760M / 740M / 890M / RX 7000 | See [docs/HCL.md](docs/HCL.md) | Cataloged in `src/common/phx_hw_profiles.c`; fail-closed until dedicated hardware bring-up. |
| **Unsupported** | Non-RDNA 3/3.5 GPUs or 256 MiB Small-BAR dGPUs | — | Not supported. |

---

## Quick Start

### 1. Download & Verify

Grab `nullarc-v0.13.0-macos26-x86_64.tar.gz` and `SHA256SUMS.txt` from **[Releases](https://github.com/AgnoyZ/nullarc/releases/latest)**, verify integrity, and extract:

```sh
shasum -a 256 -c SHA256SUMS.txt
tar -xzf nullarc-v0.13.0-macos26-x86_64.tar.gz
```

Prefer an auditable one-shot bootstrap (download, strict `SHA256SUMS.txt` verification, extract, dry-run only)?

```sh
curl -fsSL https://raw.githubusercontent.com/AgnoyZ/nullarc/main/scripts/install.sh -o nullarc-install.sh
less nullarc-install.sh          # inspect before running
bash nullarc-install.sh          # verifies SHA256SUMS.txt, then runs read-only dry-run setup
bash nullarc-install.sh --menu   # ...or launch the interactive menu
```

### 2. Guided `setup` (`--dry-run` first, then `--apply`)

**Self-contained `v0.14.0+` release archives** bundle `./nullarc-ctl` + `./install.sh` at the archive root (no repo checkout needed). The published **`v0.13.0` tarball** does not yet bundle the CLI — run it from a repo checkout with `--release-dir`:

```sh
# v0.14.0+ self-contained archive:
sudo ./nullarc-ctl setup --dry-run
sudo ./nullarc-ctl setup --apply

# current v0.13.0 tarball from a repo checkout:
sudo tools/nullarc-ctl setup --release-dir /path/to/nullarc-v0.13.0-macos26-x86_64 --dry-run
sudo tools/nullarc-ctl setup --release-dir /path/to/nullarc-v0.13.0-macos26-x86_64 --apply

# patch OpenCore EFI in the same pass (self-contained archive):
sudo ./nullarc-ctl setup --efi /Volumes/EFI --dry-run
sudo ./nullarc-ctl setup --efi /Volumes/EFI --apply
```

### 3. Patch OpenCore EFI (`oc-patch`)

```sh
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --dry-run
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --apply
```

This places `NMTrust.kext` strictly after `Lilu.kext`, enables `PhxBringup.kext` (`MinKernel 25.0.0`) and `SMCPhxSensor.kext`, disables `AMFIPass.kext`, sets `boot-args` to `phx780m=1 phx_uma_vram=2` (strict AMFI, no `phxdebug=1`), sets `csr-active-config = 03080000` (`0x803`), arms `NVRAM → Delete`, and sets `SecureBootModel = Disabled` — all behind a `--dry-run` diff, backups, `plutil -lint`/`ocvalidate` validation, and an atomic replacement. A manual cheat sheet is in **[docs/INSTALL.md](docs/INSTALL.md)**.

### 4. Reboot & Verify (`1 command`)

```sh
sudo reboot
./nullarc-ctl doctor          # HEALTHY: PASS=… WARN=0 FAIL=0
./nullarc-ctl menu            # or the interactive onboarding menu
```

> [!IMPORTANT]
> **Non-Negotiable Safety Rules**
> - **Atomic swap only:** Never overwrite or run `codesign` on a live `/System/.../NVMTLDriver.bundle` in place (triggers WindowServer `SIGBUS`). Stage, sign in stage, and swap atomically via `tools/nullarc-ctl swap` (`renamex_np(RENAME_SWAP)`).
> - **Preserve `nvrm610.conf` inode:** Always edit `nvrm610.conf` in place (`O_WRONLY | O_TRUNC`) to preserve its hardlink between `/Library/GPUBundles/nvmtl/` and `CoreTypes/.../PhxGPU/nvmtl/`.
> - **Keep strict AMFI & AuxKC intact:** Do **not** enable `AMFIPass.kext` or `amfi=0x80` / `amfi_get_out_of_my_way=0x1`. After any driver/dylib re-sign, update `NMTrustList.kext` and rebuild AuxKC via `tools/nullarc-ctl trust-sync` (preserving all 5 required AuxKC kexts; never add `PhxBringup.kext` to AuxKC).
> - **Keep `kKextBuild=36` & reseal `boot-args`:** `PhxV2Tables.h` must remain `kKextBuild=36`. Any `boot-args` edit requires `tools/nullarc-ctl reseal` (or `setup --efi`) to update `boot_args_sha256` across `startup-config.{m2,trial}.json`.
> - **Keep Wave32 interlock:** Never disable `NVMTL_COMPUTE_WAVE_SIZE=32` or the `RADV_PERFTEST=cswave32` interlock for Apple NN/MPS workloads (Wave64 simdgroup barriers hard-lock RDNA 3).

> [!NOTE]
> **Every mutating command defaults to `--dry-run`** (`setup`, `oc-patch`, `reseal`, `trust-sync`, `swap`, `rollback`, `unpatch`, `repatch`, `install`, `daemon-consolidate`). Full install details, manual EFI reference, recovery, and OTA flows: **[docs/INSTALL.md](docs/INSTALL.md)** / **[docs/INSTALL_ZH.md](docs/INSTALL_ZH.md)** · **[Unified CLI (`nullarc-ctl`)](docs/NULLARC-CTL.md)**.

---

## Building & Offline Testing

### Build Components

Requires macOS with Xcode Command Line Tools and [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK):

```sh
# Kernel extensions
sh src/phxbringup/v2/build.sh /path/to/MacKernelSDK   # PhxBringup.kext (v2, kKextBuild=36)
sh src/phxaccel/build.sh /path/to/MacKernelSDK        # PhxAccel.kext (0.3)
sh src/nmtrust/build.sh /path/to/MacKernelSDK         # NMTrust.kext (1.0.0, Lilu plugin)
sh src/smcphx/build.sh /path/to/MacKernelSDK          # SMCPhxSensor.kext (1.2.1, VirtualSMC plugin)
sh src/phxcppc/build.sh /path/to/MacKernelSDK         # PhxCPPC.kext (1.0.4)

# Userland Metal & VideoToolbox stack
sh src/nmplugin/build.sh /path/to/Vulkan-Headers/include   # NVMTLDriver.bundle
sh src/nmplugin/build-phxvcnvt.sh                          # libphxvcnvt.dylib

# Optional Stage 3 AIR -> NIR -> ACO compiler dylib (requires external Mesa build tree)
MESA_DIR=/path/to/mesa MESA_BUILD=/path/to/mesa/build sh tools/stage3_air_nir_poc/build_dylib.sh
```

### Offline CI & Regression Suites

All offline suites are strictly CPU-only (zero GPU dispatches, zero live host mutations) and run under `nice -n 15`:

```sh
# Unified 79-suite offline CI (core, security, native compute/render, Stage 3, VCN, winsys, privacy)
python3 -B tools/nullarc_offline_ci.py --jobs 2

# Targeted make suites
make test                 # Core driver, PMF, sysctl OID capacity & surface suites
make test-security        # NMTrust policy, CSPRNG, safe_fopen, Wave32 & descriptor guards
make check-wave18b        # Wave 18B multipass clear, SceneKit diagnostics & FC hardening
make test-nullarc-ctl     # Unified operations CLI isolated fake-root tests

# Repository & diff privacy / PII hygiene audit
python3 -B .github/scripts/privacy_audit.py
```

---

## Documentation

| Category | Key Guides |
|---|---|
| **Setup & Operations** | [Installation Guide](docs/INSTALL.md) · [安装指南（中文）](docs/INSTALL_ZH.md) · [Auditable Bootstrap (`scripts/install.sh`)](scripts/install.sh) · [Unified CLI (`nullarc-ctl`)](docs/NULLARC-CTL.md) · [OTA & Upgrades](docs/SEAMLESS-UPGRADE-AND-OTA.md) · [v2 Startup Contract](docs/V2-STARTUP.md) · [Release Process](docs/RELEASE-PROCESS.md) |
| **Hardware & Compatibility** | [Hardware Compatibility List (HCL)](docs/HCL.md) · [App Compatibility Matrix](docs/APP-COMPAT-MATRIX.md) · [Benchmark Dashboard](docs/BENCHMARK-DASHBOARD.md) · [Known Issues](KNOWN_ISSUES.md) · [Bugs](BUGS.md) |
| **Native Metal (G2 & Compute)** | [Native Render G2 3D Pipeline](docs/NATIVE-RENDER-G2-3D-PIPELINE.md) · [Multi-Pass RTT Pipeline](docs/NATIVE-RENDER-MULTIPASS-PIPELINE.md) · [Wave 18B Integration](docs/wave18b-integration.md) · [Native Compute Backend](docs/NATIVE-COMPUTE-BACKEND.md) · [P0 Zero-Copy](docs/NATIVE-COMPUTE-ZEROCOPY.md) · [P3 CP-DMA Blit](docs/NATIVE-COMPUTE-P3-BLIT.md) |
| **Stage 3 AIR → NIR → ACO** | [Graphics ABI v2](docs/STAGE3-AIR-NIR-GRAPHICS-ABI-V2.md) · [Graphics VS/PS Frontend](docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md) · [Wave 18B FC Readiness](docs/wave18b-fc-readiness.md) · [Phase 5C Live Compiler](docs/STAGE3-AIR-NIR-PHASE5C.md) |
| **Kernel, Security & Power** | [In-Kernel Boot (Zero `phxdebug=1`)](docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md) · [Strict AMFI & NMTrust](docs/ITEM48-SECURITY-AUDIT-AND-NMTRUST.md) · [PhxBringup Log Ring & Refusal](docs/ITEM268-PHXBRINGUP-LOGRING-AND-PT-REFUSAL.md) · [SMU 13.0.4 STAPM/STT & DYTC](docs/ITEM267-STAPM-CLIFF-AB-AND-PMF-FIX.md) · [SMCPhxSensor Sensors](docs/SMCPHX-SENSOR.md) |
| **Display, VCN & AI** | [DCN 3.1.4 Zero-Copy](docs/BUILD36-DCN-ZC.md) · [10-bit SDR Boundary](docs/ITEM47-10BIT-HDR10-BOUNDARY.md) · [VCN 4.0.2 Dynamic GPUVM](docs/VCN-GPUVM-DYNAMIC-BO-DESIGN.md) · [App Sync Profiles](docs/NVMTL-APP-PROFILES.md) · [Wave32 Local AI](tools/ai/README.md) · [Ray Tracing Probes](tools/rtprobe/README.md) |
| **Release Notes** | [v0.13.0](docs/RELEASE-v0.13.0.md) · [v0.12.0](docs/RELEASE-v0.12.0.md) · [v0.11.0](docs/RELEASE-v0.11.0.md) · [v0.10.0](docs/RELEASE-v0.10.0.md) · [v0.8.0](docs/RELEASE-v0.8.0.md) |

---

## Roadmap

See [docs/roadmap.md](docs/roadmap.md) for detailed milestone tracking.

| Horizon | Focus | Status |
|---|---|---|
| **Wave 18C** | Unblock remaining SceneKit 1x native chain (`RGBA32Float` 2DArray, `texture3d/cube` guard, `PS SPI_BARYC_CNTL`) and evaluate `FC` / `GFX_TEX_EXT` graduation. | 🚧 Active |
| **Wave 19** | GFX11 tiled 4x MSAA native render & resolve (`SW_64KB_R_X/S_X/D_X`, `SQ_RSRC_IMG_2D_MSAA`). | 📋 Planned |
| **Power & Resilience** | Default-safe GFXOFF / SDMA0 idle residency policy and continued GPU hang-isolation hardening. | 📋 Planned |
| **Hardware Generalization** | Live bring-up on additional RDNA 3 / RDNA 3.5 SKUs (`760M`, `740M`, `890M`, `RX 7000`). | 📋 Planned |
| **Deferred Scope** | External displays (HDMI / USB-C DP multi-head) and S0ix system sleep/wake. | ⏸️ Deferred |

<details>
<summary><b>Release Timeline (<code>v0.4.0</code> → <code>v0.13.0</code> + <code>main</code>)</b></summary>

- **Post-`v0.13.0` (`main` Wave 18B, PR #233–#237):** Multipass G0 clear-prefix closure, per-draw Set-0 texture/sampler tables, SceneKit 32-slot sparse buffer remap (`vbuf_slot_oob` eliminated), multi-type `fc_matrix` bit-exact, **10/10 Wave 17 coverage matrix native with 0 RADV fallbacks**.
- **[`v0.13.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.13.0) (Waves 15–18A, PR #205–#232):** Default-ON same-CB multi-pass RTT under G2, real-app `135/135` native draws, mixed Render+Blit CBs, MTKView `8/8` native, Wave 18A exactness (`point_sprite_coord`, `vfmt_matrix`, `fc_true`), `PhxBringup 2B1E2E5B` 12 KiB log ring + 9 SMU13 STT sysctls, `PhxCPPC 1.0.4` OEM DYTC, RADV full `4800 MiB` VRAM heap.
- **[`v0.12.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.12.0) (Waves 10–14E, PR #182–#204):** 60-frame native render + windowed present, 4-phase `VMIDB_SHARED` E2E, G2 20-scene coverage, `SurfaceShare` leak-free lifecycle, Graphics ABI v2 (`libnullarc_air_nir.dylib` 6 exports), `SMCPhxSensor 1.2.1` (26 keys).
- **[`v0.8.0` – `v0.11.0`](https://github.com/AgnoyZ/nullarc/releases) (Waves 6–9A):** Native Render G0 → G0.5 → G1 WindowServer 2D compositing → G2 3D pipeline, VCN 4.0.2 dynamic GPUVM BO, GFX11 reset/resilience hardening, browser video takeover.
- **[`v0.5.0` – `v0.7.0`](https://github.com/AgnoyZ/nullarc/releases):** Zero-`phxdebug=1` in-kernel PSP/MES boot, minimal SIP `0x803`, `SMCPhxSensor.kext`, Native Compute P0 zero-copy & P1–P3, Stage 3 AIR → NIR → ACO compiler, unified `tools/nullarc-ctl`.
- **[`v0.4.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.4.0):** 120 Hz DCN 3.1.4 Layer-3 async zero-copy, BAR0 VRAM hardware cursor, 10-bit SDR, VCN 4.0.2 VideoToolbox decode/encode, strict AMFI (`NMTrust.kext` + `NMTrustList.kext`).

</details>

---

## The Name

**null + arc**: the empty-set sign (`∅`) of a driver that did not exist, its ring opened into an arc bridging AMD RDNA 3 hardware to Apple's Metal API. See the [brand guide](assets/brand/README.md).

## Contributing

Read **[AGENTS.md](AGENTS.md)** before opening a pull request. Contributions must keep offline CI green (`tools/nullarc_offline_ci.py`), pass `.github/scripts/privacy_audit.py --diff origin/main` with zero PII/proprietary-symbol violations, and strictly separate offline verification from live hardware acceptance.

## License & Acknowledgments

Multiple licenses apply across components; see [LICENSE](LICENSE), [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md), and [LICENSES/](LICENSES):

| Scope | License |
|---|---|
| nullarc original code (`src/phxbringup`, `src/nmtrust`, `src/smcphx`, `src/phxcppc`, `src/vcn`, `tools/phxctl`, `tools/installer`, `tools/nullarc_ctl`, `tools/stage3_air_nir_poc`, …) | **MIT** or **GPL-2.0-only** (at your option) |
| NullMoth-derived macOS driver components (`src/phxaccel`, `src/nmplugin`, `tools/nvmtl-patches`) | **PolyForm Noncommercial 1.0.0** (no commercial use) |
| Mesa / RADV patches (`mesa-patches-phoenix`) | **MIT** |
| Prebuilt release dependencies (`libnvmtl_translate.dylib`, LLVM, AMD firmware) | **LGPL-3.0**, Apache-2.0 with LLVM Exception, and AMD firmware notices — see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) |

Forked from and built on the work of **[luuumi-dev/nullarc](https://github.com/luuumi-dev/nullarc)**, the Linux `amdgpu` team, **Mesa**, **NullMoth**, **[Cobalt64](https://cobalt64.com)**, **[Acidanthera](https://github.com/acidanthera)**, and the **AMD-OSX** community.
