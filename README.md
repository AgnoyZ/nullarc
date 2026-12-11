> **默认分支 `main`（`AgnoyZ/nullarc:main`）：本项目当前所有已合并工作的主线。**
> 分支拓扑：`main` 已取代 `upstream34/vram-layout-fix` 成为默认分支；`upstream-main` 镜像上游 `luuumi-dev/nullarc:main`（`e1bbe9d0`），`upstream34/vram-layout-fix` 作为过渡引用保留（`a6228f96`）。本仓库不发布二进制；实机验证基线与硬件准入规则见 [AGENTS.md](AGENTS.md)。
>
> **`main` 上已合并的能力：**
> - **RDNA 3（Radeon 780M / `gfx1103`）稳定性与电源**：高 UMA `clflush+mfence` 一致性修复与 4 GiB UMA 显存池（[docs/BUILD34-UMA-VRAM.md](docs/BUILD34-UMA-VRAM.md)、[tools/build34_uma_stage.py](tools/build34_uma_stage.py)）；双层 Wave32 与自动注入的 `RADV_PERFTEST` 硬互锁及受作用域约束的 `NVMTL_ALLOW_NN`（避免 RDNA3 Wave64 NN/MPS 挂死）；`nmplugin` set-0 描述符数组修复（`OpTypeArray(OpTypeImage, 128)` / 6-word bindtable mask）；SMU GPU 活动电源管理（`cg=1`、`mode=1`）、Zen 4 `PhxCPPC.kext` CPU 电源驱动，以及 RADV BO handle dup 修复。
> - **着色器缓存完整性与冷启动加速（[PR #1](https://github.com/AgnoyZ/nullarc/pull/1)）**：`NVC1` 有界、带校验、原子、版本化的缓存记录（[docs/NVMTL-CACHE-CONTRACT.md](docs/NVMTL-CACHE-CONTRACT.md)）；持久化的降位对齐守卫 SPIR-V 缓存（`ag1.*.nvc1`）与持久化 `VkPipelineCache`（`vkpipe1.*.nvc1`），在 Radeon 780M 上将冷启动 `WindowServer` 显示重配置从 `3.92–5.22 s`（冷填充 `2.18 s`）降至热路径 **`0.70 s` / `0.79 s`**。
> - **NullMoth P1/P2 对齐工作已合并到 `main`**：Metal 设备丢失与恢复（[PR #2](https://github.com/AgnoyZ/nullarc/pull/2)）；按应用配置与隔离着色器缓存（[PR #3](https://github.com/AgnoyZ/nullarc/pull/3)、[docs/NVMTL-APP-PROFILES.md](docs/NVMTL-APP-PROFILES.md)）；相机/视频 packed YUV 4:2:2（[PR #4](https://github.com/AgnoyZ/nullarc/pull/4)、[docs/ITEM37-PACKED-YUV422.md](docs/ITEM37-PACKED-YUV422.md)）；Phx 事件等待与电源 A/B 基准（[PR #5](https://github.com/AgnoyZ/nullarc/pull/5)、[docs/EVENT-WAIT.md](docs/EVENT-WAIT.md)）；基于 RADV 的 Metal 能力上报与 `capprobe` 实机验证（`8/8` 项通过、0 失败）（[PR #6](https://github.com/AgnoyZ/nullarc/pull/6)、[docs/ITEM33-METAL-CAPABILITIES.md](docs/ITEM33-METAL-CAPABILITIES.md)）；AIR 翻译器 imageblock 每 lane 坐标缩放修复与隔离 780M Wave32 对比（`72/72` PASS）（[PR #7](https://github.com/AgnoyZ/nullarc/pull/7)、[tools/item35-air-imageblock](tools/item35-air-imageblock)）。
> - **VCN 4.0.2 硬件视频解码（[docs/BUILD34-VIDEO-DECODE.md](docs/BUILD34-VIDEO-DECODE.md)）**：H.264（最高 1080p）、HEVC Main（最高 4K 3840×2160）与 HEVC Main10 10-bit P010 位精确解码（`vcnboot`、`vcndecode`；1080p 60 帧实机吞吐 170.5 fps HEVC / 84.4 fps H.264）；VideoToolbox 集成正在独立分支推进。
>
> **实机已验证的当前硬件基线**（ThinkBook 16 G6 AHP，Ryzen 7 8845H，Radeon 780M，2560×1600 120 Hz eDP，macOS Tahoe 26.7.2）：本机当前运行的实机栈（在适用处与 `main` 的 build34 kext 源码相互区分）：
> - `PhxBringup` v2 build 36（`5CCE2F74-5433-3732-AB6C-F36AC932A255`）
> - `PhxAccel` M2 桌面 + HiDPI（`1440×900 @2x` / `2560×1600`）+ DPMS 唤醒 + DCN 零拷贝（`658A4E03-14F0-3FA0-AD27-3006D0EF0948`）
> - `NVMTLDriver`，含 `NVC1` + `ag1` + `vkpipe1` 持久缓存（`ae10c8f`、`AC1DC1F2-1DE1-3143-8CF3-C627E1031E81`）
>
> **Default branch `main` (`AgnoyZ/nullarc:main`), the trunk for all merged work here.**
> Branch topology: `main` has replaced `upstream34/vram-layout-fix` as the default branch; `upstream-main` mirrors upstream `luuumi-dev/nullarc:main` (`e1bbe9d0`) and `upstream34/vram-layout-fix` is retained as a transition ref (`a6228f96`). This repository publishes no binaries; see [AGENTS.md](AGENTS.md) for live-baseline and hardware-validation rules.
>
> **Merged on `main`:**
> - **RDNA 3 (Radeon 780M / `gfx1103`) stability & power**: high-UMA `clflush+mfence` coherence fix and the 4 GiB UMA VRAM pool ([docs/BUILD34-UMA-VRAM.md](docs/BUILD34-UMA-VRAM.md), [tools/build34_uma_stage.py](tools/build34_uma_stage.py)); dual-layer Wave32 with the auto-injected `RADV_PERFTEST` hard interlock and scoped `NVMTL_ALLOW_NN` (prevents RDNA3 Wave64 NN/MPS hangs); the `nmplugin` set-0 descriptor array fix (`OpTypeArray(OpTypeImage, 128)` / 6-word bindtable mask); SMU GPU active power management (`cg=1`, `mode=1`), the Zen 4 `PhxCPPC.kext` CPU power driver, and the RADV BO handle dup fix.
> - **Shader cache integrity & cold-boot acceleration ([PR #1](https://github.com/AgnoyZ/nullarc/pull/1))**: `NVC1` bounded, checksummed, atomic, versioned cache records ([docs/NVMTL-CACHE-CONTRACT.md](docs/NVMTL-CACHE-CONTRACT.md)); the persistent lowered align-guard SPIR-V cache (`ag1.*.nvc1`) and persistent `VkPipelineCache` (`vkpipe1.*.nvc1`), cutting cold-boot `WindowServer` display reconfigure on the Radeon 780M from `3.92–5.22 s` (cold populate `2.18 s`) to **`0.70 s` / `0.79 s`** warm.
> - **NullMoth P1/P2 alignment merged on `main`**: Metal device loss & recovery ([PR #2](https://github.com/AgnoyZ/nullarc/pull/2)); per-app profiles & isolated shader caches ([PR #3](https://github.com/AgnoyZ/nullarc/pull/3), [docs/NVMTL-APP-PROFILES.md](docs/NVMTL-APP-PROFILES.md)); camera/video packed YUV 4:2:2 ([PR #4](https://github.com/AgnoyZ/nullarc/pull/4), [docs/ITEM37-PACKED-YUV422.md](docs/ITEM37-PACKED-YUV422.md)); Phx event-wait & power A/B benchmark ([PR #5](https://github.com/AgnoyZ/nullarc/pull/5), [docs/EVENT-WAIT.md](docs/EVENT-WAIT.md)); RADV-backed Metal capability reporting and `capprobe` live verification (`8/8` checks, 0 failed) ([PR #6](https://github.com/AgnoyZ/nullarc/pull/6), [docs/ITEM33-METAL-CAPABILITIES.md](docs/ITEM33-METAL-CAPABILITIES.md)); the AIR translator per-lane imageblock coordinate scale fix and isolated 780M Wave32 comparison (`72/72` PASS) ([PR #7](https://github.com/AgnoyZ/nullarc/pull/7), [tools/item35-air-imageblock](tools/item35-air-imageblock)).
> - **VCN 4.0.2 hardware video decode ([docs/BUILD34-VIDEO-DECODE.md](docs/BUILD34-VIDEO-DECODE.md))**: bit-exact H.264 (up to 1080p), HEVC Main (up to 4K 3840×2160) and HEVC Main10 10-bit P010 decode (`vcnboot`, `vcndecode`; 170.5 fps HEVC / 84.4 fps H.264 at 1080p); VideoToolbox integration is progressing on a separate branch.
>
> **Current verified live hardware baseline** (ThinkBook 16 G6 AHP, Ryzen 7 8845H, Radeon 780M, 2560×1600 120 Hz eDP, macOS Tahoe 26.7.2): the stack currently running on this machine (distinct from `main`'s build34 kext sources where applicable):
> - `PhxBringup` v2 build 36 (`5CCE2F74-5433-3732-AB6C-F36AC932A255`)
> - `PhxAccel` M2 desktop + HiDPI (`1440×900 @2x` / `2560×1600`), DPMS wake, DCN zero-copy (`658A4E03-14F0-3FA0-AD27-3006D0EF0948`)
> - `NVMTLDriver` with the `NVC1` + `ag1` + `vkpipe1` persistent caches (`ae10c8f`, `AC1DC1F2-1DE1-3143-8CF3-C627E1031E81`)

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
