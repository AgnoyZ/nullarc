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
  <b>English</b> · <a href="README_ZH.md">简体中文</a> · <a href="README_RU.md">Русский</a>
</p>

</div>

---

## Highlights

- **120 Hz Metal Desktop & Zero-Copy Scan-Out** — WindowServer composites on the Radeon 780M over DCN 3.1.4 with Layer-3 asynchronous zero-copy flipping, HiDPI `SurfaceShare`, BAR0 128 KiB physical VRAM double-buffered hardware cursor, opt-in 10-bit SDR (`ARGB2101010`), and exact eDP backlight state recovery.
- **Dual-Path Metal Execution: Mesa RADV + Native GFX11** — The retained `v0.13.0` payload ships a production Metal-over-Vulkan (Mesa RADV) path with hardware ray tracing (`512/512` hits), persistent verified shader caches, and per-app sync profiles alongside an opt-in **Native GFX11 PM4 + AIR → NIR → ACO** backend (`libnullarc_air_nir.dylib`) live-verified for compute, mixed Render+Blit CBs, same-CB multi-pass RTT, windowed present, and **10/10 native (0 RADV fallbacks)** on the Wave 17/18B graphics coverage matrix. Production cold AIR decode still uses the bundled `air-runtime/libLLVM.dylib`.
- **VCN 4.0.2 VideoToolbox Hardware Media** — Hardware decode (H.264, HEVC 8-bit & Main10 P010, 1080p AV1) and hardware encode (H.264, HEVC 8-bit & Main10 P010) on a 128 MiB high-UMA coherent arena (with opt-in dynamic GPUVM BO support) and zero-`dlopen` GUI auto-injection (WindowServer excluded).
- **Zero-`phxdebug=1` In-Kernel Boot & Strict macOS AMFI** — PSP firmware staging and MES/KIQ bring-up run inside `PhxBringup.kext` (`kKextBuild=36`, selectors 128/129) under minimal runtime SIP (`0x803`), while `NMTrust.kext` + AuxKC `NMTrustList.kext` enforce CDHash + root-owned path allow-listing with **no `AMFIPass.kext` and no `amfi=0x80`**.
- **Zen 4 Thermals, Power & Kernel Observability** — `SMCPhxSensor.kext` exposes 26 read-only AppleSMC keys with zero `wrmsr`; `PhxBringup` provides a 12 KiB root-only in-kernel log ring (`phx_log_dump`) and SMU 13.0.4 STAPM/STT telemetry; `PhxCPPC.kext` adds OEM DYTC performance tuning.
- **Self-Contained `v0.14.0` Installer (Retained `v0.13.0` Binaries)** — The release archive adds `./nullarc-ctl`, root `./install.sh` (thin wrapper for `./nullarc-ctl setup "$@"`, `--dry-run` default), bundled `tools/nullarc_ctl/` (including `transaction.py`), and `tools/security/gen-cdhash-manifest.py`. All 56 retained `v0.13.0` payload records are byte-identical; `v0.14.0` validation is offline-only and makes no live hardware claim.
- **Safe Atomic Operations & Offline CI** — `tools/nullarc-ctl` defaults to `--dry-run`, swaps live Metal bundles atomically via `renamex_np(RENAME_SWAP)`, guards the 5-kext AuxKC set, writes durable fsynced backups with automatic reverse rollback and recovery commands, and ships alongside a deterministic CPU-only offline CI runner (`tools/nullarc_offline_ci.py --list` shows the current suite catalog) and privacy/PII linter.

---

## Feature Status

> **Scope.** Hardware results below cover the `v0.13.0` payload retained in `v0.14.0`. The new installer and the independent Native Metal path on `main` have separate offline tests. The release does not include that independent path.

| Subsystem | Status | Verified Capabilities & Boundaries |
|---|---|---|
| **In-Kernel Boot & Security** | ✅ Live-Verified | Zero-`phxdebug=1` PSP/MES bring-up (`kKextBuild=36`), sealed `boot_args_sha256`, minimal SIP `0x803`, strict AMFI (`NMTrust` + `NMTrustList`). |
| **DCN 3.1.4 120 Hz Display** | ✅ Live-Verified | Layer-3 async zero-copy scan-out, scaled HiDPI `SurfaceShare`, BAR0 128 KiB VRAM HW cursor, backlight recovery, opt-in 10-bit SDR (`debug.phxfb_10bit`). |
| **Metal over Mesa RADV** | ✅ Live-Verified | Daily desktop & 3D apps, verified `NVC1`/`ag1`/`vkpipe1` caches, HWRT (`VK_DESCRIPTOR_TYPE_MUTABLE_EXT`), full `4800 MiB` VRAM heap, Wave32 compute interlock, `app-profiles.conf`. |
| **Native GFX11 Compute & Blit** | 🧪 Opt-In · Live-Verified | `NVMTL_COMPUTE_BACKEND=native`: VMID-B depth-16 async pipeline, P0 zero-copy (`1.50–1.63×` vs RADV), P1 MEC indirect dispatch, P2 2D textures, P3 MEC CP-DMA blit & mixed CBs. |
| **Native GFX11 Render G2** | 🧪 Opt-In · Live-Verified | `NVMTL_RENDER_G2=1`: same-CB multi-pass RTT (default-ON under G2), real-app `135/135` native draws, MTKView `8/8` native, windowed present (`surfshare_live_end=0`), Wave 17/18B **10/10 native / 0 fallback** matrix under `FC=1 GFX_TEX_EXT=1`. |
| **Native Metal (`main`)** | 🧪 Offline only | Strict AIR decoding, pipeline creation and command preparation for a limited compute and graphics subset. Disabled by default. |
| **Stage 3 AIR → NIR → ACO** | 🧪 Opt-In · Live-Verified | Opt-in `libnullarc_air_nir.dylib` (Graphics ABI v2: 6 exports, 3 `/usr/lib` deps): compute + graphics VS/PS, tiled depth (`SW_64KB_Z_X`), multi-type `fc_matrix` bit-exact; in the retained `v0.13.0` payload `FC` / `GFX_TEX_EXT` remain exact-`"1"` opt-in. Rebuilding requires an external Mesa build tree; production cold AIR decode keeps the bundled LLVM runtime (no standalone claim). Restricted `#269` tests are offline-only with hand-authored fixtures (metadata checks without Mesa; frontend compile only with `MESA_DIR`/`MESA_BUILD`). |
| **VCN 4.0.2 VideoToolbox** | ✅ Live-Verified | H.264 / HEVC / Main10 P010 / 1080p AV1 decode; H.264 / HEVC encode; automatic GUI injection (`NVMTL_VCNVT=1`). VP9 hits macOS x86_64 VT broker `-12906` OS boundary; B-frame encode deferred. |
| **Power, Sensors & Log Ring** | ✅ Live-Verified | `SMCPhxSensor` 1.2.1 (26 read-only SMC keys, 0 `wrmsr`), `PhxBringup` 12 KiB log ring + `phx_log_dump`, SMU 13.0.4 STAPM/STT sysctls, `PhxCPPC` 1.0.4 OEM DYTC (`DUPF`). Idle GFXOFF remains opt-in (`debug.phx_gfxoff=0`). |
| **SceneKit 1x & 4x MSAA** | 🚧 Active / Deferred | SceneKit 1x renders via RADV fallback; remaining native blockers (`air.arg_unused` / sparse buffer slots, Managed VMID-B backing, shadow-diff coherency, `PS SPI_BARYC_CNTL`) stay offline-tracked with no new live claim; 4x MSAA stays fail-closed (`0x400`/`0x800`) pending Wave 19. |
| **External Displays & S0ix** | ⏸️ Deferred | External HDMI / USB-C DP multi-head bring-up and S0ix system sleep/wake remain deferred. |

> [!NOTE]
> **Verification Contract:** Offline tests (ASan/UBSan C/C++ harnesses and Python suites) never authorize a hardware acceptance claim. Every **Live-Verified** row above refers to historical real-silicon Radeon 780M acceptance runs of the retained `v0.13.0` payload with zero GPU faults, zero `device_lost`, and `tools/nullarc_health_check.py --strict` **8/8 PASS**; it is not a live validation claim for the new `v0.14.0` installer code.

<details>
<summary><b>Verified Reference Hardware Baseline (<code>v0.13.0</code> + <code>main</code> Wave 18B; historical, not re-run for <code>v0.14.0</code>)</b></summary>

- **Reference Host:** Lenovo ThinkBook 16 G6+ AHP — AMD Ryzen 7 8845H (Hawk Point, Zen 4), **Radeon 780M** (`0x1002:0x1900`, `gfx1103`, GC 11.0.1 / DCN 3.1.4 / VCN 4.0.2 / SMU 13.0.4), 2560×1600 @ 120 Hz eDP, macOS Tahoe 26 (`Darwin 25`, `x86_64`), strict AMFI + minimal SIP `0x803`.
- **Latest Release:** [`v0.14.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.14.0) (2026-12-26, tag commit `7de0bfa`, PR #267) — self-contained transactional installer on retained `v0.13.0` payload; 68 manifest records (66 regular files + 2 symlinks), 56/56 `v0.13.0` payload records byte-identical, clean 9-CDHash `NMTrustList.kext`; **offline-only validation** (144 tests incl. 32 installer transaction tests, reproducibility, privacy audit, safe extraction) with **no live hardware validation claim**. See the linked GitHub release notes.
- **Historical Release Baseline:** [`v0.13.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.13.0) (Waves 15–18A, `02892a1e`, clean 9-CDHash release `NMTrustList.kext`, 56/56 `MANIFEST` verified). The `v0.14.0` archive retains these binaries unchanged; live evidence is inherited from [docs/RELEASE-v0.13.0.md](docs/RELEASE-v0.13.0.md) and was not re-validated live for `v0.14.0`.
- **Historical `main` Live Acceptance (Wave 18B, `0bde7dfc`):**
  - `NVMTLDriver.bundle` (`4220FE42`), `libnullarc_air_nir.dylib` (`E9C202C9`, 6 exports / 3 `/usr/lib` deps)
  - `PhxBringup.kext` v2 (`2B1E2E5B`, `kKextBuild=36`, 181/256 sysctl OIDs, `phx-debug=No`), `PhxAccel.kext` 0.3 (`FCEA4C07`), `NMTrust.kext` 1.0.0 (`E5E800F4`), `SMCPhxSensor.kext` 1.2.1 (`C2B91AF3`), `PhxCPPC.kext` 1.0.4 (`48ED9675`)
  - **82/82 `GATE_OK`** across 41 fault-gated live runs, **0** GPU faults / **0** `device_lost` / **0** `mem_ref_pt`, `phx_log_dump` 0 kernel errors, `nullarc_health_check.py --strict` **8/8 PASS**; offline CI was green at the time of that run (list the current dynamic catalog with `python3 -B tools/nullarc_offline_ci.py --list`).
- **Independent Native Metal on `main`.** At [#282](https://github.com/AgnoyZ/nullarc/pull/282), all **107/107 offline suites** passed. This count measures regression suites. Real Apple AIR coverage and GPU pixel readback remain open.

</details>

---

## Architecture

### Released driver (`v0.14.0`)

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
| **`libnullarc_air_nir.dylib`** | `PhxGPU/nvmtl` | [`tools/stage3_air_nir_poc`](tools/stage3_air_nir_poc), [`src/nmplugin/nvmtl_air_nir_abi.h`](src/nmplugin/nvmtl_air_nir_abi.h) | Opt-in Stage 3 AIR → NIR → ACO compiler dylib (Graphics ABI v2: 6 exported C symbols, 3 `/usr/lib` dependencies) supporting GFX11 Wave32 compute and graphics VS/PS shaders; rebuilding requires an external Mesa build tree (8 prebuilt static libraries). |
| **`libphxvcnvt.dylib`** | `PhxGPU/nvmtl` (embedded in bundle) | [`src/vcn`](src/vcn), [`src/vcn_plugin_bundle`](src/vcn_plugin_bundle) | VCN 4.0.2 VideoToolbox hardware decoder (H.264 / HEVC / Main10 / AV1) and encoder (H.264 / HEVC / Main10 P010). |
| **`libvulkan_radeon.dylib`** | `PhxGPU/nvmtl` | Mesa + [`mesa-patches-phoenix`](mesa-patches-phoenix) | Mesa RADV for `gfx1103` with Darwin winsys and full `DEVICE_LOCAL` VRAM heap exposure. |
| **`tools/nullarc-ctl`** / **`./nullarc-ctl`** | CLI / LaunchDaemons (`./nullarc-ctl` + `./install.sh` at `v0.14.0+` archive root) | [`tools/nullarc-ctl`](tools/nullarc-ctl), [`tools/nullarc_ctl`](tools/nullarc_ctl) | Pure Python 3 stdlib operations CLI (`preflight`, transactional `setup`, `oc-patch`, `doctor`, `diag`, `ota-check`, `reseal`, `trust-sync`, atomic `swap`/`rollback`, `install`/`unpatch`/`repatch`, `daemon-consolidate`, `menu`); root `./install.sh` is a thin `setup "$@"` wrapper. |

> `libnvmtl_translate.dylib` (Metal AIR → SPIR-V, LGPL-3.0, based on `metal2vulkan`) ships prebuilt with NullMoth's plugin. The `NVMTL` prefix comes from NullMoth — none of this is an NVIDIA driver.

### Independent Native Metal target

`NVMTLDriver.bundle` implements the Metal API in user space. In the release, the default path uses RADV and cold AIR decoding uses `air-runtime/libLLVM.dylib` or `air-opt`. The diagram below shows the target architecture for the independent path.

```mermaid
flowchart TD
  api["Metal.framework"] --> front["NVMTLDriver.bundle"]
  front --> compiler["AIR → NIR → ACO"]
  compiler -->|AMD ISA| pipeline["Pipeline state"]
  front --> runtime["Device · Queue · CommandBuffer"]
  runtime --> resources["Buffer · Texture · Heap"]
  resources --> plan["Command plan"]
  runtime --> plan
  pipeline --> plan
  plan --> pm4["GFX11 PM4"]
  pm4 --> submit["XNU · PhxBringup"]
  submit --> gpu["Radeon 780M"]
  gpu -.->|Fence| runtime
```

**Verified offline through 2L.** Hand-authored bitcode exercises a buffer read/add/write kernel and a triangle with vertex positions read from a buffer. Tests cover Mesa NIR/ACO output, Objective-C pipeline creation and PM4 preparation. A CPU reference checks triangle coverage. Real Apple-generated AIR and end-to-end GPU execution still need validation.

[2I Compute](docs/item323-air-compute-capture.md) · [2J Apple AIR checks](docs/item324-air-real-compute-acceptance.md) · [2K Render](docs/item325-air-render-capture.md) · [2L Triangle](docs/item326-air-triangle.md)

**Acceptance criteria.** The full driver must build and run without `metal2vulkan`, any Vulkan runtime (including RADV and Turnip) or `libLLVM`. Check static inputs, direct and transitive links, dynamic loading and fallback paths. Verify compute results and rendered pixels on hardware with these dependencies absent.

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

### 1. Prerequisites & Recovery Check

Before any live change, prepare a rollback path and confirm compatibility:

- **Supported host:** Radeon 780M (`gfx1103`; `0x1002:0x1900` verified, `0x1002:0x15bf` architecture-matched), macOS Tahoe 26 (`x86_64`), booting via OpenCore with `Lilu.kext` and `VirtualSMC.kext`.
- **Backups:** keep a bootable USB copy of your working EFI, plus timestamped copies of `/Library/Extensions` and `/Library/KernelCollections/AuxiliaryKernelExtensions.kc`.
- **Optional EFI mount:** mount your OpenCore EFI at an explicit mount path (for example `/Volumes/EFI`) only when using `setup --efi` or `oc-patch`.
- **Recovery warning:** `setup --apply` is transactional and snapshots a durable backup (default `/private/var/db/nullarc-ctl/setup-backups/setup-<timestamp>-<pid>/`) before its first live change. Older failed installs without durable backups (for example a historic `--aux-path` partial failure or a deleted driver with no backup) **cannot** be rolled back automatically; do not blindly retry `setup` or assume a reboot repairs a half-applied state.

### 2. Download & Verify (`v0.14.0`)

Download into a fresh private directory, verify every file listed in `SHA256SUMS.txt`, extract, and enter the archive root. **If any command fails, stop** — the `&&` chain aborts before extraction; do not continue to the setup steps.

```sh
work=$(mktemp -d) && cd "$work" &&
base=https://github.com/AgnoyZ/nullarc/releases/download/v0.14.0 &&
curl -fsSLO "$base/SHA256SUMS.txt" &&
curl -fsSLO "$base/nullarc-v0.14.0-macos26-x86_64.tar.gz" &&
curl -fsSLO "$base/MANIFEST.txt" &&
curl -fsSLO "$base/RELEASE_NOTES.md" &&
shasum -a 256 -c SHA256SUMS.txt &&
tar -xzf nullarc-v0.14.0-macos26-x86_64.tar.gz &&
cd nullarc-v0.14.0-macos26-x86_64
```

`SHA256SUMS.txt` covers the tarball, `MANIFEST.txt`, and `RELEASE_NOTES.md`; all three are downloaded before verification, and `&&` prevents extraction after any download or checksum failure (update the version tag and filename for later releases). The archive root contains `./nullarc-ctl`, `./install.sh`, `tools/nullarc_ctl/` (including `transaction.py`), and the retained `v0.13.0` payload directories; `install/install.sh` and `install/uninstall.sh` are retained legacy files. The repository's auditable [scripts/install.sh](scripts/install.sh) is an optional alternative for downloading, verifying, and extracting the release and running `preflight` + `setup --dry-run`; inspect it in the repository before use.

### 3. Review Dry-Run, Then Apply Explicitly

In the extracted archive directory, root `./install.sh` is a thin wrapper for `./nullarc-ctl setup "$@"`; both default to **`--dry-run`** and only change the system when you pass `--apply`. Choose **one** path — normal setup or EFI+setup (`--efi /Volumes/EFI`) — and do not run both.

**Normal path (no EFI patch in this pass).** Preview the plan:

```sh
sudo ./install.sh                        # default --dry-run; equivalent: sudo ./nullarc-ctl setup --dry-run
```

Review the planned changes and rollback/recovery command. Only if you approve the plan, apply explicitly:

```sh
sudo ./install.sh --apply                # explicit apply; equivalent: sudo ./nullarc-ctl setup --apply
```

**EFI path (mutually exclusive alternative).** With OpenCore EFI mounted at an explicit path, preview the combined setup + EFI plan:

```sh
sudo ./install.sh --efi /Volumes/EFI     # default --dry-run with EFI plan; equivalent: sudo ./nullarc-ctl setup --efi /Volumes/EFI --dry-run
```

Review both the system and EFI plans. Only if you approve them, apply explicitly:

```sh
sudo ./install.sh --efi /Volumes/EFI --apply   # explicit apply; equivalent: sudo ./nullarc-ctl setup --efi /Volumes/EFI --apply
```

- Pass setup flags directly to `./install.sh` (`--efi`, `--backup-dir`, `--apply`); do not pass the `setup` subcommand to the wrapper. Do not also run `./nullarc-ctl setup` or `oc-patch` for the same pass: the wrapper already invokes `setup`, and `setup --efi` already runs `oc-patch` + reseal. Avoid double application.
- **CLI vs legacy:** `./nullarc-ctl` is the full CLI (`preflight`, `setup`, `oc-patch`, `doctor`, `menu`, `rollback`, …). The archive's `install/install.sh` (`--windowserver`, `--check`) is retained byte-identical from `v0.13.0` for compatibility only; it is not the transactional path and must not be used for new installs. From a repository checkout, use `tools/nullarc-ctl` (`tools/nullarc-ctl.sh` is the legacy compatibility shim).
- **Older releases:** `v0.13.0` archives do not bundle the CLI; from a repository checkout run `sudo tools/nullarc-ctl setup --release-dir /path/to/nullarc-v0.13.0-macos26-x86_64 --dry-run`, review the plan, then run the same command with `--apply` only if approved, under the same prerequisites and recovery warning.
- **Transactional behavior:** `setup --apply` preflights compatibility, integrity, signatures, trust images, required bundles, complete `kmutil` argv (`-A`/`--auxiliary-path`, never `--aux-path`) and optional `--efi` / `--consolidate-daemons` before the first live change. It stages/lints/signs/verifies `NMTrustList.kext` and builds+inspects a candidate AuxKC in staging before atomic publication; backups and manifest JSON/TSV are fsynced fail-closed; existing same-type replacements use `renamex_np(RENAME_SWAP)`, the live driver is never overwritten or signed in place, and `nvrm610.conf` keeps its inode. Failures before the first live change abort cleanly; later failures trigger automatic verified reverse rollback when possible. Interrupted earlier setups are verified and rolled back on the next `--apply`; a dry-run previews and fails closed with the recovery command.
- **Rollback & recovery limit:** `setup` prints the exact recovery command with the **actual backup directory** it created (default `/private/var/db/nullarc-ctl/setup-backups/setup-<timestamp>-<pid>/`, containing `manifest.json`, `manifest.tsv`, verified `files/`, and staging artifacts). Use that exact printed path:

```sh
sudo ./nullarc-ctl rollback --backup-dir "<actual-backup-dir-printed-by-setup>" --apply
```

  If automatic rollback fails, preserve the backup directory, `manifest.json`, `rollback-failed.json`, and active marker as evidence and run the printed command (do not delete evidence or start another transaction). For older partial installs without durable backups, automatic rollback is impossible: inspect with `./nullarc-ctl preflight` and `./nullarc-ctl doctor`, restore from a known-good release, Time Machine, or bootable EFI backup, or reinstall cleanly after reviewing `setup --dry-run`; reboot only after a verified successful `--apply`.

### 4. Reboot & Verify

After a verified successful `--apply`, reboot manually when ready, then return to the extracted release directory (the path printed by `mktemp -d`, then `nullarc-v0.14.0-macos26-x86_64`) and run the post-checks:

```sh
./nullarc-ctl doctor          # HEALTHY: PASS=… WARN=0 FAIL=0
./nullarc-ctl menu            # or the interactive onboarding menu
./nullarc-ctl ota-check       # optional OTA readiness audit
```

### 5. Optional: Patch OpenCore EFI Separately (`oc-patch`)

Use this only if you did **not** use `setup --efi`; otherwise skip it (do not patch twice). From the extracted release directory, preview first:

```sh
sudo ./nullarc-ctl preflight --efi /Volumes/EFI
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --dry-run
```

Review the diff and printed rollback command. Only after review, apply explicitly:

```sh
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --apply
```

This places `NMTrust.kext` strictly after `Lilu.kext`, enables `PhxBringup.kext` (`MinKernel 25.0.0`) and `SMCPhxSensor.kext`, disables `AMFIPass.kext`, sets `boot-args` to `phx780m=1 phx_uma_vram=2` (strict AMFI, no `phxdebug=1`), sets `csr-active-config = 03080000` (`0x803`), arms `NVRAM → Delete`, and sets `SecureBootModel = Disabled` — all behind a `--dry-run` diff, backups, `plutil -lint`/`ocvalidate` validation, and an atomic replacement. A manual cheat sheet is in **[docs/INSTALL.md](docs/INSTALL.md)**.

> [!IMPORTANT]
> **Non-Negotiable Safety Rules**
> - **Atomic swap only:** Never overwrite or run `codesign` on a live `/System/.../NVMTLDriver.bundle` in place (triggers WindowServer `SIGBUS`). Stage, sign in stage, and swap atomically via `./nullarc-ctl swap` (`tools/nullarc-ctl swap` from a repo checkout; `renamex_np(RENAME_SWAP)`).
> - **Preserve `nvrm610.conf` inode:** Always edit `nvrm610.conf` in place (`O_WRONLY | O_TRUNC`) to preserve its hardlink between `/Library/GPUBundles/nvmtl/` and `CoreTypes/.../PhxGPU/nvmtl/`.
> - **Keep strict AMFI & AuxKC intact:** Do **not** enable `AMFIPass.kext` or `amfi=0x80` / `amfi_get_out_of_my_way=0x1`. After any driver/dylib re-sign, update `NMTrustList.kext` and rebuild AuxKC via `./nullarc-ctl trust-sync` (`tools/nullarc-ctl trust-sync` from a repo checkout; preserving all 5 required AuxKC kexts, never add `PhxBringup.kext` to AuxKC).
> - **Keep `kKextBuild=36` & reseal `boot-args`:** `PhxV2Tables.h` must remain `kKextBuild=36`. Any `boot-args` edit requires `./nullarc-ctl reseal` (`tools/nullarc-ctl reseal` from a repo checkout) or `setup --efi` to update `boot_args_sha256` across `startup-config.{m2,trial}.json`.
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

# Optional Stage 3 AIR -> NIR -> ACO compiler dylib (requires external Mesa build tree with
# 8 prebuilt static libraries; build recipe is LLVM-free, production cold AIR decode still uses libLLVM)
MESA_DIR=/path/to/mesa MESA_BUILD=/path/to/mesa/build sh tools/stage3_air_nir_poc/build_dylib.sh
```

### Offline CI & Regression Suites

All offline suites are strictly CPU-only (zero GPU dispatches, zero live host mutations) and run under `nice -n 15`:

```sh
# Unified offline CI catalog (dynamic; --list prints the current suites and groups)
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
nice -n 15 python3 -B tools/nullarc_offline_ci.py --list

# Targeted make suites
make test                 # Core driver, PMF, sysctl OID capacity & surface suites
make test-security        # NMTrust policy, CSPRNG, safe_fopen, Wave32 & descriptor guards
make check-wave18b        # Wave 18B multipass clear, SceneKit diagnostics & FC hardening
make test-nullarc-ctl     # Unified operations CLI isolated fake-root tests
make test-item309-g2-stage3b  # Stage 3B runtime adapter (CPU only)

# Restricted AIR frontend integration test (#269; hand-authored fixtures; metadata-only without Mesa;
# full frontend compile only when MESA_DIR/MESA_BUILD point at an external Mesa build tree)
nice -n 15 python3 -B tests/test_item312_air_frontend_integration.py

# Repository & diff privacy / PII hygiene audit
python3 -B .github/scripts/privacy_audit.py
```

---

## Documentation

| Category | Key Guides |
|---|---|
| **Setup & Operations** | [Installation Guide](docs/INSTALL.md) · [安装指南（中文）](docs/INSTALL_ZH.md) · [Auditable Bootstrap (`scripts/install.sh`)](scripts/install.sh) · [Unified CLI (`nullarc-ctl`)](docs/NULLARC-CTL.md) · [OTA & Upgrades](docs/SEAMLESS-UPGRADE-AND-OTA.md) · [v2 Startup Contract](docs/V2-STARTUP.md) · [Release Process](docs/RELEASE-PROCESS.md) |
| **Hardware & Compatibility** | [Hardware Compatibility List (HCL)](docs/HCL.md) · [App Compatibility Matrix](docs/APP-COMPAT-MATRIX.md) · [Benchmark Dashboard](docs/BENCHMARK-DASHBOARD.md) · [Known Issues](KNOWN_ISSUES.md) · [Bugs](BUGS.md) |
| **Native Metal (G2 & Compute)** | [Native Render G2 3D Pipeline](docs/NATIVE-RENDER-G2-3D-PIPELINE.md) · [Multi-Pass RTT Pipeline](docs/NATIVE-RENDER-MULTIPASS-PIPELINE.md) · [Wave 18B Integration](docs/wave18b-integration.md) · [Native Compute Backend](docs/NATIVE-COMPUTE-BACKEND.md) · [P0 Zero-Copy](docs/NATIVE-COMPUTE-ZEROCOPY.md) · [P3 CP-DMA Blit](docs/NATIVE-COMPUTE-P3-BLIT.md) · [G2 Dependency Stage 1](docs/item302-native-g2-dependency-stage1.md) · [Stage 3A G2 Contracts](docs/item304-native-g2-backend-ops-stage3a.md) · [Stage 3B G2 Adapter](docs/item309-g2-stage3b-runtime-adapter.md) |
| **Stage 3 AIR → NIR → ACO** | [Graphics ABI v2](docs/STAGE3-AIR-NIR-GRAPHICS-ABI-V2.md) · [Graphics VS/PS Frontend](docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md) · [Wave 18B FC Readiness](docs/wave18b-fc-readiness.md) · [Phase 5C Live Compiler](docs/STAGE3-AIR-NIR-PHASE5C.md) · [LLVM-Free AIR Decode Pilot](docs/item303-llvm-free-air-decode.md) · [Restricted AIR Frontend Tests (#269)](docs/item312-air-frontend-integration.md) |
| **Kernel, Security & Power** | [In-Kernel Boot (Zero `phxdebug=1`)](docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md) · [Strict AMFI & NMTrust](docs/ITEM48-SECURITY-AUDIT-AND-NMTRUST.md) · [PhxBringup Log Ring & Refusal](docs/ITEM268-PHXBRINGUP-LOGRING-AND-PT-REFUSAL.md) · [SMU 13.0.4 STAPM/STT & DYTC](docs/ITEM267-STAPM-CLIFF-AB-AND-PMF-FIX.md) · [SMCPhxSensor Sensors](docs/SMCPHX-SENSOR.md) |
| **Display, VCN & AI** | [DCN 3.1.4 Zero-Copy](docs/BUILD36-DCN-ZC.md) · [10-bit SDR Boundary](docs/ITEM47-10BIT-HDR10-BOUNDARY.md) · [VCN 4.0.2 Dynamic GPUVM](docs/VCN-GPUVM-DYNAMIC-BO-DESIGN.md) · [App Sync Profiles](docs/NVMTL-APP-PROFILES.md) · [Wave32 Local AI](tools/ai/README.md) · [Ray Tracing Probes](tools/rtprobe/README.md) |
| **Release Notes** | [v0.14.0 (GitHub release notes)](https://github.com/AgnoyZ/nullarc/releases/tag/v0.14.0) · [v0.13.0](docs/RELEASE-v0.13.0.md) · [v0.12.0](docs/RELEASE-v0.12.0.md) · [v0.11.0](docs/RELEASE-v0.11.0.md) · [v0.10.0](docs/RELEASE-v0.10.0.md) · [v0.8.0](docs/RELEASE-v0.8.0.md) |

---

## Roadmap

See [docs/roadmap.md](docs/roadmap.md) for detailed milestone tracking.

| Horizon | Focus | Status |
|---|---|---|
| **Native Metal 2M–2P** | Vertex color interpolation (2M), standalone build (2N), Apple AIR render fixtures (2O) and system `metallib` coverage (2P). | In development |
| **Native Metal 3D–3G** | Device and queue lifecycle (3D), resource ownership (3E), command planning (3F), synchronization and submission (3G). | In development |
| **Wave 19** | GFX11 tiled 4x MSAA native render & resolve (`SW_64KB_R_X/S_X/D_X`, `SQ_RSRC_IMG_2D_MSAA`). | 📋 Planned |
| **Power & Resilience** | Default-safe GFXOFF / SDMA0 idle residency policy and continued GPU hang-isolation hardening. | 📋 Planned |
| **Hardware Generalization** | Live bring-up on additional RDNA 3 / RDNA 3.5 SKUs (`760M`, `740M`, `890M`, `RX 7000`). | 📋 Planned |
| **Deferred Scope** | External displays (HDMI / USB-C DP multi-head) and S0ix system sleep/wake. | ⏸️ Deferred |

<details>
<summary><b>Release Timeline (<code>v0.4.0</code> → <code>v0.14.0</code> + <code>main</code>)</b></summary>

- **[`v0.14.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.14.0) (2026-12-26, tag `7de0bfa`, PR #267):** Self-contained installer release on retained `v0.13.0` payload — archive root adds `./nullarc-ctl`, thin root `./install.sh` (`setup "$@"`, `--dry-run` default), `tools/nullarc_ctl/*.py` incl. `transaction.py`, and `tools/security/gen-cdhash-manifest.py`; shared transactional `setup` with all-phase preflight, staged trust/AuxKC verification, fsynced durable backups, automatic reverse rollback, and recovery commands; legacy `install/` scripts retained byte-identical. 68 manifest records (66 regular + 2 symlinks); 56/56 `v0.13.0` payload records byte-identical; archive SHA-256 `0c3578ad869c838ffc6f49b6e77824550783b955d7a770e2763cf6a1ba42c012`; offline-only validation (144 tests incl. 32 transaction tests, reproducibility, privacy, safe extraction) — no live validation and no new driver features claimed.
- Earlier work covered G2 contracts (#260, #262, #266), buffer ownership (#264), the AIR reader and frontend (#263, #265, #269) and atomic test builds (#268).
- **`main` · Native Metal** — G2 draw validation (3C), strict AIR loading and caching, compute and render pipeline tests and a CPU triangle reference. The standalone path remains disabled by default. [#272](https://github.com/AgnoyZ/nullarc/pull/272) · [#276](https://github.com/AgnoyZ/nullarc/pull/276) · [#279](https://github.com/AgnoyZ/nullarc/pull/279) · [#280](https://github.com/AgnoyZ/nullarc/pull/280) · [#281](https://github.com/AgnoyZ/nullarc/pull/281) · [#282](https://github.com/AgnoyZ/nullarc/pull/282)
- **Post-`v0.13.0` (`main` Wave 18B, PR #233–#237, historical live acceptance `0bde7dfc`):** Multipass G0 clear-prefix closure, per-draw Set-0 texture/sampler tables, SceneKit 32-slot sparse buffer remap (`vbuf_slot_oob` eliminated), multi-type `fc_matrix` bit-exact, **10/10 Wave 17 coverage matrix native with 0 RADV fallbacks**; historical hardware evidence only (not re-run for `v0.14.0`).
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
