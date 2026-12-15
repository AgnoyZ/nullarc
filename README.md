> **默认分支 `main`（`AgnoyZ/nullarc:main`）：本项目当前所有已合并工作的主线，现已发布 [`v0.4.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.4.0) 正式版。**
> 分支拓扑：`main` 已取代 `upstream34/vram-layout-fix` 成为默认分支；`upstream-main` 镜像上游 `luuumi-dev/nullarc:main`（`e1bbe9d0`），`upstream34/vram-layout-fix` 作为过渡引用保留（`a6228f96`）。已实机验收的预编译驱动包与 `SHA256SUMS.txt` 发布在 GitHub Releases；实机验证基线与硬件准入规则见 [AGENTS.md](AGENTS.md)。
>
> **`main` 上已合并的核心里程碑（PR #1–#22）：**
> - **RDNA 3（Radeon 780M / `gfx1103`）稳定性、电源与渲染兼容**：高 UMA `clflush+mfence` 一致性修复与 4 GiB UMA 显存池（[docs/BUILD34-UMA-VRAM.md](docs/BUILD34-UMA-VRAM.md)）；双层 Wave32 与自动注入 `RADV_PERFTEST` 硬互锁及受作用域约束的 `NVMTL_ALLOW_NN`；`nmplugin` set-0 描述符数组修复；SMU GPU 活动电源管理（`cg=1`、`mode=1`）与 `PhxCPPC.kext`；着色器缓存完整性与冷启动提速（[PR #1](https://github.com/AgnoyZ/nullarc/pull/1)）；NullMoth P1/P2 对齐（[PR #2](https://github.com/AgnoyZ/nullarc/pull/2)–[PR #7](https://github.com/AgnoyZ/nullarc/pull/7)）；本地 AI Wave32 推理封装（[PR #14](https://github.com/AgnoyZ/nullarc/pull/14)）；RDNA3 硬件光追/OpenGL/多视图兼容探针（[PR #15](https://github.com/AgnoyZ/nullarc/pull/15)）。
> - **DCN 3.1.4 显示管线（零拷贝、硬件光标、10-bit SDR、内屏亮度恢复）**：第 3 层异步零拷贝翻转（[PR #9](https://github.com/AgnoyZ/nullarc/pull/9)）；HiDPI 缩放零拷贝 `NVMTL_PHX_SURFSHARE`（[PR #10](https://github.com/AgnoyZ/nullarc/pull/10)）；统一安装/审计/卸载/回滚工具链（[PR #11](https://github.com/AgnoyZ/nullarc/pull/11)）；原生 2560×1600 与缩放 HiDPI 硬件光标及 BAR0 128 KiB 物理 VRAM 双缓冲根因修复（[PR #12](https://github.com/AgnoyZ/nullarc/pull/12)、[PR #16](https://github.com/AgnoyZ/nullarc/pull/16)）；可选 10-bit SDR (`ARGB2101010`) 动态模式表刷新与 `EBUSY` 门禁（[PR #13](https://github.com/AgnoyZ/nullarc/pull/13)）；内屏用户亮度与瞬态 0/息屏分离及唤醒/切模式精确恢复（[PR #19](https://github.com/AgnoyZ/nullarc/pull/19)）。
> - **VCN 4.0.2 VideoToolbox 全链路硬件解码与编码**：v2 `PhxBringup` 全 MC 预分配与 Linux `vcn_v4_0_stop_dpg_mode` 对齐（[PR #17](https://github.com/AgnoyZ/nullarc/pull/17)）；`libphxvcnvt.dylib` H.264 / HEVC Main / HEVC Main10 (P010) 硬解与 H.264 / HEVC 硬编插件（[PR #18](https://github.com/AgnoyZ/nullarc/pull/18)）；`NVMTLDriver.bundle` 重打包签名与 `nvrm610.conf` (`NVMTL_VCNVT=1`) 无 `dlopen` 系统 GUI 自动注入（[PR #20](https://github.com/AgnoyZ/nullarc/pull/20)）。
> - **内核/用户态安全加固与严格 AMFI 代码签名保留（[PR #21](https://github.com/AgnoyZ/nullarc/pull/21)）**：v2 `SurfaceShare` CSPRNG 64-bit cookie 与常量时间校验、`BoTable`/`WiredBudget` 防溢出原语、`nvmtl_safe_fopen` 防符号/硬链接打开，以及 `NMTrust.kext`（Lilu 插件）+ AuxKC `NMTrustList.kext` 按 CDHash + 根属目录白名单放行，实现无 `AMFIPass`、无 `amfi_get_out_of_my_way=0x1` / `amfi=0x80` 的严格 macOS AMFI 与 Library Validation。
>
> **`v0.4.0` 之后已合入 `main` 的里程碑（PR #24–#33）：**
> - 统一安装器 v0.4.0 与 OTA `PhxGPU` 恢复（[PR #24](https://github.com/AgnoyZ/nullarc/pull/24)）；逐应用运行时同步配置与统一 `NVMTL_VCNVT` 门禁（[PR #25](https://github.com/AgnoyZ/nullarc/pull/25)）；Metal 光追端到端实机验收（[PR #26](https://github.com/AgnoyZ/nullarc/pull/26) + [PR #29](https://github.com/AgnoyZ/nullarc/pull/29)，512/512 hits @ 0.318 ms）。
> - 基线/CI 对齐（[PR #30](https://github.com/AgnoyZ/nullarc/pull/30)）：`AGENTS.md` 与 `main` 同步、漂移测试修复、完整 `make test` 全绿，并启用 macOS Intel 离线 CI（离线验证，非实机验收）。
> - GFXOFF 遥测与互锁（[PR #31](https://github.com/AgnoyZ/nullarc/pull/31)）：`GRBM_STATUS` 掩码修正（`0x0DE3 -> 0x2004`）、`smu13 cgPolicy` 感知 GFX parked、SDMA0 CGCG / RLC arm 回读；受控 SDMA0 unhalt 下实机验证 **17/17 次真实 GFXOFF 进入/唤醒**（20 s A/B + 60 s soak，0 faults，平均 socket 16.45 W → 14.73 W，下探 1.87 W），默认启动仍为 `debug.phx_gfxoff=0` / SDMA0 halted。
> - UMA / BO / GPUVM / 复位加固（[PR #32](https://github.com/AgnoyZ/nullarc/pull/32)）：14 项真实 UMA/BO/GPUVM/SurfaceShare/SoftReset/Watchdog/ClientTeardown/NVMTL `DeviceRemoved` 修复 + 3 套 ASan+UBSan 压力测试（`test-core` 34/34）；实机 5 进程并发 Metal+IOSurface 并 `_exit(0)` 压力验证 **0 字节 VRAM 泄漏**（`+138.4 MiB -> delta 0`）与 0 faults。
> - 128 MiB VCN 高 UMA 相干 arena（[PR #33](https://github.com/AgnoyZ/nullarc/pull/33)）：`uma-wb-chunk`（`134,217,728 B`，`debug.phx_vcn_arena_source=1` 默认，`/Users/Shared/gpu/phxvcn-arena-bar0` kill-switch）实机 `vcn_media_probe --live --expect-pool-mib 128` 0 失败（H.264/HEVC/Main10 双路径编解码 + AV1 8/10-bit 1080p 硬件 VT 预检通过）；12-bit SIP 审计记录（实机 `0x87F`，`0x803`/`0x843` 最小运行时候选）。
> - `app-profiles.conf` 注释解析修复（Item #80）：注释行在分词前跳过，避免长注释（含文档预设自带的 14 词注释）令整个文件被静默拒绝；此前实机 A/B 已验证普通应用 `-commit` 延迟约 55× 降低，同时保留相机/视频通话/VT/UURemote 的 `strict_sync` 与 WindowServer 的 `compositor`。
>
> **实机已验证的当前硬件基线（`v0.4.0`）**（ThinkBook 16 G6 AHP，Ryzen 7 8845H，Radeon 780M，2560×1600 120 Hz eDP，macOS Tahoe 26.7.2，严格 AMFI 开启）：
> - `PhxBringup.kext` v2 build 36（`D5FDA1EF-DB5E-325D-BD8F-1011F3675485`）— 加固版 MM/CSPRNG + VCN 4.0.2 硬解硬编
> - `PhxAccel.kext` 0.3（`96594E77-4593-3299-862E-FE6DF3455F6F`）— HiDPI 缩放异步零拷贝 + VRAM 硬件光标 + 10-bit SDR 开关 + 内屏亮度精确恢复
> - `NMTrust.kext` 1.0.0（`E5E800F4-1D9D-3636-95B5-68C2C8EA5672`）+ AuxKC `NMTrustList.kext` — 保留 macOS 严格 AMFI / Library Validation
> - `NVMTLDriver.bundle`（`38562569-86B1-357D-88D4-FDC5FCF1FDBE`）+ `libphxvcnvt.dylib`（`1751256A-26C8-3996-8C76-C36410873BC2`）— `NVC1`/`ag1`/`vkpipe1` 缓存 + `nvmtl_safe_fopen` + 系统 GUI 无感自动 VCN 4.0.2 注入

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/brand/nullarc-logo-dark.svg">
    <img src="assets/brand/nullarc-logo-light.svg" alt="nullarc" width="420">
  </picture>
</p>

<p align="center">
  <b>Metal, DCN 3.1.4 Zero-Copy Display &amp; VCN 4.0.2 VideoToolbox on AMD Radeon 780M for macOS Tahoe.</b><br>
  v2 GPU bring-up, WindowServer compositing, Metal over Vulkan (Mesa RADV), hardware video decode/encode,<br>
  and strict macOS AMFI / Library Validation retention for Phoenix / Hawk Point APUs (RDNA 3, GC 11.0.1, gfx1103).
</p>

<p align="center">
  <img alt="macOS Tahoe 26" src="https://img.shields.io/badge/macOS-Tahoe%2026.7.2-0B0D12?logo=apple&logoColor=white">
  <img alt="Radeon 780M gfx1103" src="https://img.shields.io/badge/GPU-Radeon%20780M%20%C2%B7%20gfx1103-FF3D2E?logo=amd&logoColor=white">
  <img alt="Metal over Vulkan" src="https://img.shields.io/badge/Metal-over%20Vulkan%20(RADV)-7C5CFF">
  <a href="https://github.com/AgnoyZ/nullarc/releases/tag/v0.4.0"><img alt="Release v0.4.0" src="https://img.shields.io/badge/release-v0.4.0-00B894"></a>
  <a href="LICENSE"><img alt="License" src="https://img.shields.io/badge/license-multi-FF2D87"></a>
</p>

<p align="center"><b>English / 中文</b> · <a href="README_RU.md">Русский (upstream)</a></p>

---

## Status (`v0.4.0` + post-release PR #24–#33)

Verified on **ThinkBook 16 G6 AHP** (AMD Ryzen 7 8845H, Radeon 780M `gfx1103`, 2560×1600 120 Hz eDP, macOS Tahoe 26.7.2 `25G332`) with strict macOS AMFI enabled:

| Area | `v0.4.0` Status |
|---|---|
| **Desktop & HiDPI** | WindowServer composites on the 780M at 120 Hz with Layer-3 asynchronous zero-copy scan-out (`debug.phxfb_zerocopy=1`, `debug.phxfb_zc_async=1`) and scaled HiDPI `NVMTL_PHX_SURFSHARE` zero-copy. |
| **Hardware Cursor & Backlight** | Dedicated BAR0 128 KiB physical VRAM double-buffered DCN 3.1.4 hardware cursor (`debug.phxfb_hwcursor=1`) across native and HiDPI modes; exact eDP user-brightness restoration across display sleep/wake and mode rebinds. |
| **10-bit SDR** | Opt-in 30-bit SDR (`ARGB2101010`, default `debug.phxfb_10bit=0`) with live 11↔22 mode-table refresh and `EBUSY` sysctl gate ([docs/ITEM47-10BIT-HDR10-BOUNDARY.md](docs/ITEM47-10BIT-HDR10-BOUNDARY.md)). |
| **VideoToolbox (VCN 4.0.2)** | Full hardware H.264 / HEVC Main / HEVC Main10 (P010) decode and H.264 / HEVC encode via `libphxvcnvt.dylib` + `NVMTLDriver.bundle` (`NVMTL_VCNVT=1` automatic zero-`dlopen` GUI injection, WindowServer excluded). |
| **Strict AMFI / Security** | `NMTrust.kext` (Lilu plugin) + AuxKC `NMTrustList.kext` CDHash + root-directory allow-list; runs without `AMFIPass.kext` or `amfi=0x80` / `amfi_get_out_of_my_way=0x1` ([docs/ITEM48-SECURITY-AUDIT-AND-NMTRUST.md](docs/ITEM48-SECURITY-AUDIT-AND-NMTRUST.md)). |
| **Metal / Shader Cache / Local AI** | Persistent verified `NVC1` / `ag1` / `vkpipe1` shader caches (0.70–0.79 s warm WindowServer reconfig); Wave32 + `RADV_PERFTEST=cswave32` hard interlock; RADV Vulkan HWRT verified (`tools/rtprobe/`); local AI wrapper (`tools/ai/`). |
| **Power / GFXOFF** | Opt-in `debug.phx_gfxoff` (default `0`) with fail-closed SDMA0-halt guard; PR #31 live-verified 17/17 real-silicon entries/wakes under controlled SDMA0 unhalt (default boot stays gate-off/halted). Opt-in `debug.phx_pm_gfx_min` (default `0` = PMFW floor) lets mode 1/2 raise the clock floor; range clamping keeps `HardMin <= SoftMax`. |
| **Open / Next** | VCN 4.0.2 VP9 macOS x86_64 VT broker `-12906` quirk and audited B-frame encode remain; idle GFXOFF stays opt-in pending a supported default-on SDMA0-unhalt policy; external displays and S4 sleep/wake remain deferred. |

Active boundaries and defect history are tracked in [KNOWN_ISSUES.md](KNOWN_ISSUES.md), [BUGS.md](BUGS.md), and [docs/roadmap.md](docs/roadmap.md).

## How it works

```mermaid
flowchart TD
  apps["Apps · WindowServer · VideoToolbox"] -->|Metal| plugin["NVMTLDriver.bundle<br/>Metal on Vulkan + auto VCNVT"]
  plugin -->|"AIR → SPIR-V"| xlate["libnvmtl_translate"]
  plugin -->|Vulkan| radv["Mesa RADV<br/>libvulkan_radeon.dylib"]
  apps -->|VideoToolbox| vcnvt["libphxvcnvt.dylib<br/>H.264 / HEVC decode & encode"]
  plugin -->|IOAccelerator| accel["PhxAccel.kext<br/>NMXAccel · PhxAMDFB · PhxAGDC"]
  radv -->|"IOKit user client"| bringup["PhxBringup.kext (v2 build 36)<br/>PSP · MES · GPUVM · VCN 4.0.2"]
  vcnvt -->|"Coherent-MC VCN"| bringup
  bringup --> gpu[("Radeon 780M (gfx1103)")]
  accel -->|"Async zero-copy + VRAM cursor"| panel["eDP panel · DCN 3.1.4"]
  nmtrust["NMTrust.kext + NMTrustList.kext"] -.->|"CDHash + path allow-list"| plugin
```

| Component | Installed in | Source | Role |
|---|---|---|---|
| `PhxBringup.kext` (v2) | OpenCore `EFI/OC/Kexts` | [`src/phxbringup/v2`](src/phxbringup/v2), [`src/phxbringup/core`](src/phxbringup/core) | PSP firmware bring-up, SMU/PM, MES queues, per-process GPUVM, 4 GiB UMA VRAM pool, CSPRNG `SurfaceShare`, and coherent-MC VCN 4.0.2 engine (`kKextBuild=36`). |
| `PhxAccel.kext` | Auxiliary Kernel Collection (`/Library/Extensions`) | [`src/phxaccel`](src/phxaccel) | `NMXAccel` IOAccelerator, `PhxAMDFB` Layer-3 async zero-copy display pipeline, BAR0 VRAM hardware cursor, opt-in 10-bit SDR, exact eDP brightness restore, and `PhxAGDC`. |
| `NMTrust.kext` + `NMTrustList.kext` | OpenCore `EFI/OC/Kexts` + AuxKC (`/Library/Extensions`) | [`src/nmtrust`](src/nmtrust) | Lilu plugin hooking `mac_file_check_library_validation` / `mac_file_check_mmap` to allow-list only verified driver CDHashes inside root-owned driver directories while keeping strict AMFI active system-wide. |
| `NVMTLDriver.bundle` | `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU`, symlinked from `/Library/GPUBundles` | [`src/nmplugin`](src/nmplugin) | Metal-over-Vulkan plugin, zero-copy IOSurfaces, verified shader caches, `nvmtl_safe_fopen`, Wave32 NN interlock, and embedded `libnmxvt`/`libnvencvt` auto-registration (`NVMTL_VCNVT=1`). |
| `libphxvcnvt.dylib` | `PhxGPU/nvmtl` (and embedded in `NVMTLDriver.bundle`) | [`src/vcn`](src/vcn), [`src/nmplugin/phxvcnvt*`](src/nmplugin) | VideoToolbox H.264 / HEVC Main / HEVC Main10 hardware decoder and H.264 / HEVC hardware encoder for VCN 4.0.2. |
| `libvulkan_radeon.dylib` | `PhxGPU/nvmtl` | Mesa + [`mesa-patches-phoenix`](mesa-patches-phoenix) | RADV for `gfx1103` with Darwin winsys. |
| v2 Boot & Feature Daemons | `/Library/LaunchDaemons/local.phxv2startup.plist`, `local.nullarc.phx-{zerocopy,power-tune,vcn,m2-rearm}.plist` | [`docs/V2-STARTUP.md`](docs/V2-STARTUP.md), [`tools/installer`](tools/installer) | Sealed `boot_args_sha256` GPU bring-up, zero-copy/hwcursor arming, SMU/CPPC power tuning, and VCN 4.0.2 firmware staging with per-feature kill switches. |

`libnvmtl_translate.dylib` (Metal AIR → SPIR-V, LGPL-3.0, based on `metal2vulkan`) ships prebuilt with NullMoth's plugin. The `NVMTL` prefix comes from NullMoth as well: none of this is an NVIDIA driver.

## Installing

Download `nullarc-v0.4.0-macos26-x86_64.tar.gz` and `SHA256SUMS.txt` from the **[AgnoyZ/nullarc Releases page](https://github.com/AgnoyZ/nullarc/releases)** and follow **[docs/INSTALL.md](docs/INSTALL.md)**.

> [!IMPORTANT]
> - With `NMTrust.kext` + AuxKC `NMTrustList.kext`, **do not** enable `AMFIPass.kext` or `amfi=0x80` / `amfi_get_out_of_my_way=0x1`: strict macOS AMFI and Library Validation stay enabled.
> - Whenever you rebuild or re-sign `NVMTLDriver.bundle` or GPU dylibs, regenerate `/Library/Extensions/NMTrustList.kext` with `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext` and rebuild AuxKC before rebooting.
> - Never overwrite or `codesign` a live `/System/.../NVMTLDriver.bundle` in place (causes WindowServer `SIGBUS`); stage, sign, and atomically swap via `renamex_np(RENAME_SWAP)`. Always edit `nvrm610.conf` in place to preserve its hardlink inode.
> - `phxdebug=1` must remain in `boot-args` while userspace `mesboot` bootstraps KIQ/MES via root-gated debug selectors; any `boot-args` edit on a v2-sealed host requires updating `boot_args_sha256` in `/Users/Shared/phx-v2/startup/startup-config.{m2,trial}.json`.

## Building & Testing

On macOS (Xcode Command Line Tools + [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK)):

```sh
sh src/phxbringup/v2/build.sh /path/to/MacKernelSDK   # PhxBringup.kext (v2, kKextBuild=36)
sh src/phxaccel/build.sh /path/to/MacKernelSDK        # PhxAccel.kext (0.3)
sh src/nmtrust/build.sh /path/to/MacKernelSDK         # NMTrust.kext (1.0.0, Lilu plugin)
sh src/nmplugin/build.sh                              # NVMTLDriver.bundle
sh src/nmplugin/build-phxvcnvt.sh                     # libphxvcnvt.dylib
```

Unit and offline regression suites run without touching the live system:

```sh
make test
make test-security
```

See [tools/installer/README.md](tools/installer/README.md) for the offline-tested installer/audit CLI and [tools/ai/README.md](tools/ai/README.md) for Wave32-interlocked local AI inference on RADV Vulkan.

## The name

**null + arc**: the empty-set sign of a driver that did not exist, its ring opened into an arc.
See the [brand guide](assets/brand/README.md).

## License and credits

Several licenses apply; see [LICENSE](LICENSE), [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and [LICENSES/](LICENSES).

- Code written for nullarc (`src/phxbringup`, `src/nmtrust`, `src/vcn`, `tools/phxctl`, `tools/installer`, …): MIT, or GPL-2.0-only at your option.
- `src/phxaccel`, `src/nmplugin`, `tools/nvmtl-patches`: derived from NullMoth's macOS driver, **PolyForm Noncommercial 1.0.0** — no commercial use.
- `mesa-patches-phoenix`: MIT, as Mesa. Release packages also carry LGPL-3.0 (shader translator), LLVM and AMD firmware; see the notices.

Forked from and built on the work of **[luuumi-dev/nullarc](https://github.com/luuumi-dev/nullarc)**, the Linux `amdgpu` team, Mesa, NullMoth, [Cobalt64](https://cobalt64.com), [Acidanthera](https://github.com/acidanthera), and the AMD-OSX community.
