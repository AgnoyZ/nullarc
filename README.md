> **默认分支 `main`（`AgnoyZ/nullarc:main`）：本项目当前所有已合并工作的主线，现已发布 [`v0.4.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.4.0) 正式版。**
> 分支拓扑：`main` 已取代 `upstream34/vram-layout-fix` 成为默认分支；`upstream-main` 镜像上游 `luuumi-dev/nullarc:main`（`e1bbe9d0`），`upstream34/vram-layout-fix` 作为过渡引用保留（`a6228f96`）。已实机验收的预编译驱动包与 `SHA256SUMS.txt` 发布在 GitHub Releases；实机验证基线与硬件准入规则见 [AGENTS.md](AGENTS.md)。
>
> **`main` 上已合并的核心里程碑（PR #1–#21）：**
> - **RDNA 3（Radeon 780M / `gfx1103`）稳定性、电源与渲染兼容**：高 UMA `clflush+mfence` 一致性修复与 4 GiB UMA 显存池（[docs/BUILD34-UMA-VRAM.md](docs/BUILD34-UMA-VRAM.md)）；双层 Wave32 与自动注入 `RADV_PERFTEST` 硬互锁及受作用域约束的 `NVMTL_ALLOW_NN`；`nmplugin` set-0 描述符数组修复；SMU GPU 活动电源管理（`cg=1`、`mode=1`）与 `PhxCPPC.kext`；着色器缓存完整性与冷启动提速（[PR #1](https://github.com/AgnoyZ/nullarc/pull/1)）；NullMoth P1/P2 对齐（[PR #2](https://github.com/AgnoyZ/nullarc/pull/2)–[PR #7](https://github.com/AgnoyZ/nullarc/pull/7)）；本地 AI Wave32 推理封装（[PR #14](https://github.com/AgnoyZ/nullarc/pull/14)）；RDNA3 硬件光追/OpenGL/多视图兼容探针（[PR #15](https://github.com/AgnoyZ/nullarc/pull/15)）。
> - **DCN 3.1.4 显示管线（零拷贝、硬件光标、10-bit SDR、内屏亮度恢复）**：第 3 层异步零拷贝翻转（[PR #9](https://github.com/AgnoyZ/nullarc/pull/9)）；HiDPI 缩放零拷贝 `NVMTL_PHX_SURFSHARE`（[PR #10](https://github.com/AgnoyZ/nullarc/pull/10)）；统一安装/审计/卸载/回滚工具链（[PR #11](https://github.com/AgnoyZ/nullarc/pull/11)）；原生 2560×1600 与缩放 HiDPI 硬件光标及 BAR0 128 KiB 物理 VRAM 双缓冲根因修复（[PR #12](https://github.com/AgnoyZ/nullarc/pull/12)、[PR #16](https://github.com/AgnoyZ/nullarc/pull/16)）；可选 10-bit SDR (`ARGB2101010`) 动态模式表刷新与 `EBUSY` 门禁（[PR #13](https://github.com/AgnoyZ/nullarc/pull/13)）；内屏用户亮度与瞬态 0/息屏分离及唤醒/切模式精确恢复（[PR #19](https://github.com/AgnoyZ/nullarc/pull/19)）。
> - **VCN 4.0.2 VideoToolbox 全链路硬件解码与编码**：v2 `PhxBringup` 全 MC 预分配与 Linux `vcn_v4_0_stop_dpg_mode` 对齐（[PR #17](https://github.com/AgnoyZ/nullarc/pull/17)）；`libphxvcnvt.dylib` H.264 / HEVC Main / HEVC Main10 (P010) 硬解与 H.264 / HEVC 硬编插件（[PR #18](https://github.com/AgnoyZ/nullarc/pull/18)）；`NVMTLDriver.bundle` 重打包签名与 `nvrm610.conf` (`NVMTL_VCNVT=1`) 无 `dlopen` 系统 GUI 自动注入（[PR #20](https://github.com/AgnoyZ/nullarc/pull/20)）。
> - **内核/用户态安全加固与严格 AMFI 代码签名保留（[PR #21](https://github.com/AgnoyZ/nullarc/pull/21)）**：v2 `SurfaceShare` CSPRNG 64-bit cookie 与常量时间校验、`BoTable`/`WiredBudget` 防溢出原语、`nvmtl_safe_fopen` 防符号/硬链接打开，以及 `NMTrust.kext`（Lilu 插件）+ AuxKC `NMTrustList.kext` 按 CDHash + 根属目录白名单放行，实现无 `AMFIPass`、无 `amfi_get_out_of_my_way=0x1` / `amfi=0x80` 的严格 macOS AMFI 与 Library Validation。
>
> **实机已验证的当前硬件基线（`v0.4.0`）**（ThinkBook 16 G6 AHP，Ryzen 7 8845H，Radeon 780M，2560×1600 120 Hz eDP，macOS Tahoe 26.7.2，严格 AMFI 开启）：
> - `PhxBringup.kext` v2 build 36（`D5FDA1EF-DB5E-325D-BD8F-1011F3675485`）— 加固版 MM/CSPRNG + VCN 4.0.2 硬解硬编
> - `PhxAccel.kext` 0.3（`96594E77-4593-3299-862E-FE6DF3455F6F`）— HiDPI 缩放异步零拷贝 + VRAM 硬件光标 + 10-bit SDR 开关 + 内屏亮度精确恢复
> - `NMTrust.kext` 1.0.0（`E5E800F4-1D9D-3636-95B5-68C2C8EA5672`）+ AuxKC `NMTrustList.kext` — 保留 macOS 严格 AMFI / Library Validation
> - `NVMTLDriver.bundle`（`38562569-86B1-357D-88D4-FDC5FCF1FDBE`）+ `libphxvcnvt.dylib`（`1751256A-26C8-3996-8C76-C36410873BC2`）— `NVC1`/`ag1`/`vkpipe1` 缓存 + `nvmtl_safe_fopen` + 系统 GUI 无感自动 VCN 4.0.2 注入
>
> **Default branch `main` (`AgnoyZ/nullarc:main`), the trunk for all merged work here — now released as [`v0.4.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.4.0).**
> Branch topology: `main` has replaced `upstream34/vram-layout-fix` as the default branch; `upstream-main` mirrors upstream `luuumi-dev/nullarc:main` (`e1bbe9d0`) and `upstream34/vram-layout-fix` is retained as a transition ref (`a6228f96`). Live-verified prebuilt archives and `SHA256SUMS.txt` are published on GitHub Releases; see [AGENTS.md](AGENTS.md) for live-baseline and hardware-validation rules.
>
> **Merged highlights on `main` (PR #1–#21):**
> - **RDNA 3 (Radeon 780M / `gfx1103`) stability, power & graphics compatibility**: high-UMA `clflush+mfence` coherence fix and 4 GiB UMA VRAM pool ([docs/BUILD34-UMA-VRAM.md](docs/BUILD34-UMA-VRAM.md)); dual-layer Wave32 + auto-injected `RADV_PERFTEST` interlock and scoped `NVMTL_ALLOW_NN`; `nmplugin` set-0 descriptor array fix; SMU GPU active PM (`cg=1`, `mode=1`) and `PhxCPPC.kext`; `NVC1`/`ag1`/`vkpipe1` persistent shader caches ([PR #1](https://github.com/AgnoyZ/nullarc/pull/1)); NullMoth P1/P2 alignment ([PR #2](https://github.com/AgnoyZ/nullarc/pull/2)–[PR #7](https://github.com/AgnoyZ/nullarc/pull/7)); local AI Wave32 Vulkan wrapper ([PR #14](https://github.com/AgnoyZ/nullarc/pull/14)); RDNA3 HWRT/OpenGL/multiview compatibility probes ([PR #15](https://github.com/AgnoyZ/nullarc/pull/15)).
> - **DCN 3.1.4 display pipeline (zero-copy, HW cursor, 10-bit SDR, brightness restore)**: Layer-3 async zero-copy flip ([PR #9](https://github.com/AgnoyZ/nullarc/pull/9)); scaled HiDPI zero-copy via `NVMTL_PHX_SURFSHARE` ([PR #10](https://github.com/AgnoyZ/nullarc/pull/10)); unified install/audit/uninstall/rollback toolkit ([PR #11](https://github.com/AgnoyZ/nullarc/pull/11)); native & scaled HiDPI hardware cursor with dedicated BAR0 128 KiB VRAM double-buffer ([PR #12](https://github.com/AgnoyZ/nullarc/pull/12), [PR #16](https://github.com/AgnoyZ/nullarc/pull/16)); opt-in 10-bit SDR (`ARGB2101010`) live mode refresh with `EBUSY` sysctl gate ([PR #13](https://github.com/AgnoyZ/nullarc/pull/13)); persistent eDP user-brightness separation and exact wake/rebind restore ([PR #19](https://github.com/AgnoyZ/nullarc/pull/19)).
> - **VCN 4.0.2 VideoToolbox hardware decode & encode**: v2 `PhxBringup` all-MC arena and Linux `vcn_v4_0_stop_dpg_mode` fix ([PR #17](https://github.com/AgnoyZ/nullarc/pull/17)); `libphxvcnvt.dylib` H.264 / HEVC Main / HEVC Main10 (P010) HW decode and H.264 / HEVC HW encode ([PR #18](https://github.com/AgnoyZ/nullarc/pull/18)); signed `NVMTLDriver.bundle` repack with `nvrm610.conf` (`NVMTL_VCNVT=1`) zero-`dlopen` automatic GUI VideoToolbox injection ([PR #20](https://github.com/AgnoyZ/nullarc/pull/20)).
> - **Kernel/userspace security hardening & strict AMFI code-signing retention ([PR #21](https://github.com/AgnoyZ/nullarc/pull/21))**: CSPRNG 64-bit `SurfaceShare` cookie with constant-time validation, overflow-safe `BoTable`/`WiredBudget` quotas, `nvmtl_safe_fopen` symlink/hardlink guards, and `NMTrust.kext` (Lilu plugin) + AuxKC `NMTrustList.kext` per-CDHash + root-only-folder allow-listing — running the full 780M graphics & VCN stack with `AMFIPass` disabled and zero `amfi_get_out_of_my_way=0x1` / `amfi=0x80` bypasses.
>
> **Current verified live hardware baseline (`v0.4.0`)** (ThinkBook 16 G6 AHP, Ryzen 7 8845H, Radeon 780M, 2560×1600 120 Hz eDP, macOS Tahoe 26.7.2, strict AMFI enabled):
> - `PhxBringup.kext` v2 build 36 (`D5FDA1EF-DB5E-325D-BD8F-1011F3675485`) — hardened MM/CSPRNG + VCN 4.0.2 decode/encode
> - `PhxAccel.kext` 0.3 (`96594E77-4593-3299-862E-FE6DF3455F6F`) — scaled HiDPI async zero-copy + VRAM HW cursor + opt-in 10-bit SDR + exact brightness restore
> - `NMTrust.kext` 1.0.0 (`E5E800F4-1D9D-3636-95B5-68C2C8EA5672`) + AuxKC `NMTrustList.kext` — strict macOS AMFI / Library Validation preserved
> - `NVMTLDriver.bundle` (`38562569-86B1-357D-88D4-FDC5FCF1FDBE`) + `libphxvcnvt.dylib` (`1751256A-26C8-3996-8C76-C36410873BC2`) — `NVC1`/`ag1`/`vkpipe1` caches + `nvmtl_safe_fopen` + automatic GUI VCN 4.0.2 injection

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/brand/nullarc-logo-dark.svg">
    <img src="assets/brand/nullarc-logo-light.svg" alt="nullarc" width="420">
  </picture>
</p>

<p align="center">
  <b>Metal on AMD Radeon 780M (soon also Radeon 740M and 760M) for macOS Tahoe.</b><br>
  GPU bring-up, a display driver WindowServer composites on, and Metal over Vulkan (Mesa RADV)<br>
  for Phoenix / Hawk Point APUs (RDNA 3, GC 11.0.1, gfx1103).
</p>

<p align="center">
  <img alt="macOS Tahoe 26" src="https://img.shields.io/badge/macOS-Tahoe%2026-0B0D12?logo=apple&logoColor=white">
  <img alt="Radeon 780M gfx1103" src="https://img.shields.io/badge/GPU-Radeon%20780M%20%C2%B7%20gfx1103-FF3D2E?logo=amd&logoColor=white">
  <img alt="Metal over Vulkan" src="https://img.shields.io/badge/Metal-over%20Vulkan%20(RADV)-7C5CFF">
  <a href="https://github.com/luuumi-dev/nullarc/actions/workflows/ci.yml"><img alt="CI" src="https://github.com/luuumi-dev/nullarc/actions/workflows/ci.yml/badge.svg"></a>
  <a href="LICENSE"><img alt="License" src="https://img.shields.io/badge/license-multi-FF2D87"></a>
</p>

<p align="center"><b>English</b> · <a href="README_RU.md">Русский</a></p>

---

## Status

Measured on the reference machine — Firebat U6C, Ryzen 7 H 255, Radeon 780M, 2560×1600 120 Hz eDP, macOS Tahoe 26.6.2 —
in October 2026:

| | |
|---|---|
| **Desktop** | WindowServer composites on the 780M at the panel's 120 Hz. CoreAnimation runs at 119–120 fps; dragging a window, 116 fps. |
| **Liquid Glass** | Dock, widgets, Control Center and in-app glass are drawn by the GPU with Apple's own compositor shaders (translated). |
| **Metal in apps** | Every process gets the Metal device, sandboxed WebKit GPU processes included. About 46 apps checked with no crashes, Safari, Chess and Spotify among them. |
| **Display sleep / wake** | Works. |
| **First use of a new effect** | A one-time pause of about 1–3 s while its shader is translated and compiled. After that it comes from the disk cache. |
| **Not yet** | External displays (HDMI, USB-C), hardware video decode/encode, backlight control. |

Other Radeon 780M / 760M machines (Phoenix, Hawk Point) are untested.

Known bugs and gaps, ranked by severity, are tracked in [BUGS.md](BUGS.md) (in Russian).

## How it works

```mermaid
flowchart TD
  apps["Apps · WindowServer"] -->|Metal| plugin["NVMTLDriver.bundle<br/>Metal objects on Vulkan"]
  plugin -->|"AIR → SPIR-V"| xlate["libnvmtl_translate"]
  plugin -->|Vulkan| radv["Mesa RADV<br/>libvulkan_radeon.dylib"]
  plugin -->|IOAccelerator| accel["PhxAccel.kext<br/>NMXAccel · PhxAMDFB · PhxAGDC"]
  radv -->|"IOKit user client"| bringup["PhxBringup.kext<br/>PSP · MES · GPUVM"]
  bringup --> gpu[("Radeon 780M")]
  accel -->|scan-out| panel["eDP panel · DCN 3.1.4"]
```

| Component | Installed in | Source | Role |
|---|---|---|---|
| `PhxBringup.kext` | OpenCore `EFI/OC/Kexts` | [`src/phxbringup`](src/phxbringup) | Loads firmware through the PSP, powers up GFX (SMU/IMU), starts the MES scheduler and the compute and graphics queues, gives every process its own GPUVM address space, implements the BO/submit ABI RADV uses. |
| `PhxAccel.kext` | Auxiliary kernel collection | [`src/phxaccel`](src/phxaccel) | `NMXAccel` IOAccelerator, the `PhxAMDFB` framebuffer (VRAM pool, 120 Hz vblank, frame copy to scan-out) and `PhxAGDC` display control. |
| `NVMTLDriver.bundle` | `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU`, linked from `/Library/GPUBundles` | [`src/nmplugin`](src/nmplugin) | The Metal driver plugin: Metal on Vulkan, zero-copy IOSurfaces, shader caches. |
| `libvulkan_radeon.dylib` | `PhxGPU/nvmtl` | Mesa + [`mesa-patches-phoenix`](mesa-patches-phoenix) | RADV for gfx1103 with a Darwin winsys. |
| `phxboot` | LaunchDaemon `local.phxboot` | [`tools/phxctl/phxboot.sh`](tools/phxctl/phxboot.sh) | Brings the GPU up at boot before WindowServer opens the panel, with fail-safes that fall back to the firmware framebuffer. |

`libnvmtl_translate.dylib` (Metal AIR → SPIR-V, LGPL-3.0, based on metal2vulkan) ships prebuilt with NullMoth's
plugin; its source is attached to every release. The `NVMTL` prefix is NullMoth's too: none of this is an NVIDIA driver.

## Installing

Download `nullarc-<version>.zip` from the [releases page](https://github.com/luuumi-dev/nullarc/releases) and follow
**[docs/INSTALL.md](docs/INSTALL.md)**. In short: add `PhxBringup.kext` and the boot-args to OpenCore, reboot, run
`sudo ./install.sh --windowserver` from the release folder, reboot twice.

> [!WARNING]
> WindowServer only loads an ad-hoc signed driver with AMFI relaxed (`amfi=0x80`, `amfi_get_out_of_my_way=0x1`).
> That turns library validation off system-wide and FairPlay playback (Apple TV+, Netflix in Safari) stops working.
> `uninstall.sh` and the guide's last section undo everything.

## Building

On the Mac (Command Line Tools, [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK)):

```sh
sh src/phxbringup/build.sh /path/to/MacKernelSDK      # PhxBringup.kext
sh src/phxaccel/build.sh /path/to/MacKernelSDK        # PhxAccel.kext
```

The plugin builds from `src/nmplugin/NVMTLDevice.m`, which includes the rest of `src/nmplugin`. RADV: Mesa
`f5cb8ee0` + Cobalt64's Darwin patches + [`mesa-patches-phoenix`](mesa-patches-phoenix/README.txt).

Unit tests (firmware parsing, IP discovery) run on Linux or macOS and in CI:

```sh
make fixtures   # Phoenix firmware from linux-firmware
make test
```

## Notable fixes

- **Zero-copy IOSurfaces** — textures are linear images over the surface's own pages; WindowServer CPU 77 % → 36 %.
- **Surface keep cache** — CoreAnimation re-wraps the same IOSurfaces every frame; keeping their imports took a dragged window from 64–69 to 116 fps.
- **VRAM pool** — per-allocation contiguous memory fragmented after hours and display wake froze; one 512 MB pool now.
- **RADV mutable descriptor lists** — indexed by the sorted binding order instead of the original one; broke CoreImage blurs and Tahoe's layered icons.
- **Nested loop unrolling (Mesa 0006)** — a new compositor shader variant compiled ~2 s in RADV, one loop level per optimisation round; now ~1 s with identical code.

## The name

**null + arc**: the empty-set sign of a driver that did not exist, its ring opened into an arc.
See the [brand guide](assets/brand/README.md).

## License and credits

Several licenses apply; see [LICENSE](LICENSE), [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and [LICENSES/](LICENSES).

- Code written for nullarc (`src/phxbringup`, `tools/phxctl`, …): MIT, or GPL-2.0-only at your option.
- `src/phxaccel`, `src/nmplugin`, `tools/nvmtl-patches`: derived from NullMoth's macOS driver, **PolyForm Noncommercial 1.0.0** — no commercial use.
- `mesa-patches-phoenix`: MIT, as Mesa. Release packages also carry LGPL-3.0 (shader translator), LLVM and AMD firmware; see the notices.

Built on the work of the Linux `amdgpu` team, Mesa, NullMoth, [Cobalt64](https://cobalt64.com),
[Acidanthera](https://github.com/acidanthera) and the AMD-OSX community.
