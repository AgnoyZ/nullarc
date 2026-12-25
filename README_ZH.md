<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/brand/nullarc-logo-dark.svg">
  <img src="assets/brand/nullarc-logo-light.svg" alt="nullarc" width="420">
</picture>

<p>
  <strong>面向 macOS Tahoe 26 的 AMD Radeon 780M（RDNA 3 / <code>gfx1103</code>）全栈图形驱动</strong><br>
  全内核态 v2 自举 · DCN 3.1.4 120 Hz 零拷贝显示 · Metal over RADV 与原生 GFX11（AIR → NIR → ACO）<br>
  VCN 4.0.2 VideoToolbox 硬解/硬编 · Zen 4 SMC 传感器 · 保留严格 macOS AMFI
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
  <a href="#核心亮点">核心亮点</a> ·
  <a href="#功能状态矩阵">状态矩阵</a> ·
  <a href="#系统架构">系统架构</a> ·
  <a href="#硬件兼容性">硬件兼容</a> ·
  <a href="#快速开始">快速开始</a> ·
  <a href="#构建与离线测试">构建测试</a> ·
  <a href="#文档导航">文档导航</a> ·
  <a href="#路线图与发布历史">路线图</a> ·
  <a href="https://github.com/AgnoyZ/nullarc/releases">Releases</a>
</p>

<p>
  <a href="README.md">English</a> · <b>简体中文</b> · <a href="README_RU.md">Русский (upstream)</a>
</p>

</div>

---

## 核心亮点

- **120 Hz Metal 桌面与零拷贝显示管线** — WindowServer 在 Radeon 780M 上通过 DCN 3.1.4 实现第 3 层异步零拷贝扫描输出、HiDPI 缩放 `SurfaceShare`、BAR0 128 KiB 物理 VRAM 双缓冲硬件光标、可选 10-bit SDR（`ARGB2101010`）以及熄屏/切换模式后的 eDP 亮度精确恢复。
- **双路径 Metal 执行：Mesa RADV + 原生 GFX11** — 默认提供生产级 Metal-over-Vulkan（Mesa RADV）路径（支持硬件光追 `512/512` 命中、持久校验着色器缓存与按应用同步策略），同时内置可选的 **原生 GFX11 PM4 + AIR → NIR → ACO** 后端（`libnullarc_air_nir.dylib`），已实机跑通原生计算、混合 Render+Blit CB、同 CB 多遍 RTT、窗口呈现，并在 Wave 17/18B 覆盖率矩阵达成 **10/10 全量原生（0 次 RADV 回退）**。
- **VCN 4.0.2 VideoToolbox 硬件编解码** — 支持 H.264、HEVC 8-bit / Main10 P010 与 1080p AV1 硬件解码，以及 H.264 / HEVC 8-bit & Main10 P010 硬件编码，运行在 128 MiB 高 UMA 相干 arena（并支持可选动态 GPUVM BO）上，系统 GUI 无感自动注入（自动排除 WindowServer）。
- **免 `phxdebug=1` 全内核态自举与严格 AMFI** — PSP 固件暂存与 MES/KIQ 启动由 `PhxBringup.kext`（`kKextBuild=36`，selector 128/129）在内核态直接完成，配合最小运行时 SIP（`0x803`）与 `NMTrust.kext` + AuxKC `NMTrustList.kext` 的 CDHash + 根属路径白名单，**无需 `AMFIPass.kext` 与 `amfi=0x80`**。
- **Zen 4 温控、功耗与内核可观测性** — `SMCPhxSensor.kext` 只读发布 26 个 AppleSMC 键（零 `wrmsr`）；`PhxBringup` 内置 12 KiB root 只读内核日志环（`phx_log_dump`）与 SMU 13.0.4 STAPM/STT 遥测；`PhxCPPC.kext` 提供白名单 OEM DYTC 性能模式切换。
- **原子安全运维与 79 套离线 CI** — `tools/nullarc-ctl` 默认 `--dry-run`，通过 `renamex_np(RENAME_SWAP)` 免重启原子切换 Metal 驱动并守护 AuxKC 5-kext 完整性，配套 `tools/nullarc_health_check.py --strict`、79 套纯 CPU 离线 CI 以及隐私/PII 审计器。

---

## 功能状态矩阵

| 子系统 | 状态 | 实机已验证能力与诚实边界 |
|---|---|---|
| **内核自举与安全** | ✅ 实机验收 | 免 `phxdebug=1` 内核态 PSP/MES 启动（`kKextBuild=36`）、`boot_args_sha256` 密封校验、最小 SIP `0x803`、严格 AMFI（`NMTrust` + `NMTrustList`）。 |
| **DCN 3.1.4 120 Hz 显示** | ✅ 实机验收 | 第 3 层异步零拷贝翻转、HiDPI `SurfaceShare`、BAR0 128 KiB VRAM 硬件光标、亮度状态机恢复、可选 10-bit SDR（`debug.phxfb_10bit`）。 |
| **Metal over Mesa RADV** | ✅ 实机验收 | 日常桌面与 3D 应用、`NVC1`/`ag1`/`vkpipe1` 校验缓存、硬件光追（`VK_DESCRIPTOR_TYPE_MUTABLE_EXT`）、完整 `4800 MiB` 显存堆、Wave32 计算硬互锁、`app-profiles.conf`。 |
| **原生 GFX11 计算与 Blit** | 🧪 Opt-In · 实机验收 | `NVMTL_COMPUTE_BACKEND=native`：VMID-B 深度 16 异步管线、P0 零拷贝（对比 RADV 提速 `1.50–1.63×`）、P1 MEC 间接派发、P2 2D 纹理、P3 MEC CP-DMA Blit 与混合 CB。 |
| **原生 GFX11 渲染 G2** | 🧪 Opt-In · 实机验收 | `NVMTL_RENDER_G2=1`：同 CB 多遍 RTT 默认开启、真实应用 `135/135` 原生 draw、MTKView `8/8` 原生、窗口呈现（`surfshare_live_end=0`），`FC=1 GFX_TEX_EXT=1` 下 Wave 17/18B 达成 **10/10 原生 / 0 回退**。 |
| **Stage 3 AIR → NIR → ACO** | 🧪 Opt-In · 实机验收 | 独立 `libnullarc_air_nir.dylib`（Graphics ABI v2：6 导出符号 / 3 个 `/usr/lib` 依赖）：覆盖计算与图形 VS/PS、tiled depth（`SW_64KB_Z_X`）与多类型 `fc_matrix` 位精确；`FC` / `GFX_TEX_EXT` 保持 exact-`"1"` 可选启用。 |
| **VCN 4.0.2 VideoToolbox** | ✅ 实机验收 | H.264 / HEVC / Main10 P010 / 1080p AV1 硬解；H.264 / HEVC 硬编；系统 GUI 自动注入（`NVMTL_VCNVT=1`）。VP9 受 macOS x86_64 VT broker `-12906` 系统边界限制；B 帧编码暂缓。 |
| **功耗、传感器与日志环** | ✅ 实机验收 | `SMCPhxSensor` 1.2.1（26 个只读 SMC 键，0 `wrmsr`）、`PhxBringup` 12 KiB 日志环 + `phx_log_dump`、SMU 13.0.4 STAPM/STT sysctl、`PhxCPPC` 1.0.4 OEM DYTC（`DUPF`）。空闲 GFXOFF 保持可选关闭（`debug.phx_gfxoff=0`）。 |
| **SceneKit 1x 与 4x MSAA** | 🚧 推进中 / 延后 | SceneKit 1x 当前通过 RADV 回退正常渲染，剩余原生阻塞（2DArray `RGBA32Float` / `texture3d` 门禁 / `PS SPI_BARYC_CNTL`）列入 Wave 18C；4x MSAA 保持 fail-closed（`0x400`/`0x800`）留待 Wave 19。 |
| **外接显示器与 S0ix 睡眠** | ⏸️ 暂缓 | 外接 HDMI / USB-C DP 多屏热插拔与 S0ix 睡眠唤醒暂缓推进。 |

> [!NOTE]
> **验证边界声明：** 离线测试（ASan/UBSan C/C++ 单测与 Python 套件）绝不代表实机验收。上表所有标注 **实机验收** 的能力均已在真机 Radeon 780M 上通过零 GPU 故障、零 `device_lost` 及 `tools/nullarc_health_check.py --strict` **8/8 PASS** 验证。

<details>
<summary><b>当前实机验证参考基线（<code>v0.13.0</code> + <code>main</code> Wave 18B）</b></summary>

- **参考主机：** Lenovo ThinkBook 16 G6+ AHP — AMD Ryzen 7 8845H（Hawk Point，Zen 4）、**Radeon 780M**（`0x1002:0x1900`，`gfx1103`，GC 11.0.1 / DCN 3.1.4 / VCN 4.0.2 / SMU 13.0.4）、2560×1600 @ 120 Hz eDP、macOS Tahoe 26（`Darwin 25`，`x86_64`），严格 AMFI + 最小 SIP `0x803`。
- **最新正式发布：** [`v0.13.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.13.0)（Waves 15–18A，`02892a1e`，发行包内置纯净 9-CDHash `NMTrustList.kext`，56/56 `MANIFEST` 校验通过）。
- **最新 `main` 实机验收（Wave 18B，`0bde7dfc`）：**
  - `NVMTLDriver.bundle`（`4220FE42`）、`libnullarc_air_nir.dylib`（`E9C202C9`，6 导出 / 3 个 `/usr/lib` 依赖）
  - `PhxBringup.kext` v2（`2B1E2E5B`，`kKextBuild=36`，181/256 sysctl OID，`phx-debug=No`）、`PhxAccel.kext` 0.3（`FCEA4C07`）、`NMTrust.kext` 1.0.0（`E5E800F4`）、`SMCPhxSensor.kext` 1.2.1（`C2B91AF3`）、`PhxCPPC.kext` 1.0.4（`48ED9675`）
  - 41 轮带安全门禁实机测试 **82/82 `GATE_OK`**、**0** GPU 故障 / **0** `device_lost` / **0** `mem_ref_pt`、`phx_log_dump` 0 内核错误、`nullarc_health_check.py --strict` **8/8 PASS**、全量离线 CI **79/79 PASS**。

</details>

---

## 系统架构

```mermaid
flowchart TD
  apps["macOS 应用 · WindowServer · VideoToolbox"] -->|Metal| plugin["NVMTLDriver.bundle<br/>Metal-over-RADV · 原生 GFX11 G2/计算 · 自动 VCNVT"]

  plugin -->|"默认路径: AIR → SPIR-V"| xlate["libnvmtl_translate.dylib"]
  xlate --> radv["Mesa RADV<br/>libvulkan_radeon.dylib"]
  radv -->|"IOKit 用户态客户端 (VMID A)"| bringup

  plugin -->|"可选路径: AIR → NIR → ACO"| airnir["libnullarc_air_nir.dylib<br/>Graphics ABI v2 (6 导出 / 3 系统库)"]
  airnir -.->|"GFX11 Wave32 ISA"| plugin
  plugin -->|"可选原生 PM4 (VMID B)"| bringup["PhxBringup.kext (v2, kKextBuild=36)<br/>内核态 PSP/MES · SMU13 · GPUVM · VCN 4.0.2 · 日志环"]

  apps -->|VideoToolbox| vcnvt["libphxvcnvt.dylib<br/>H.264 · HEVC · Main10 · AV1"]
  vcnvt -->|"相干 UMA / 动态 GPUVM"| bringup

  plugin -->|IOAccelerator| accel["PhxAccel.kext<br/>NMXAccel · PhxAMDFB · PhxAGDC"]
  accel -->|"第 3 层异步零拷贝 + VRAM 光标"| panel["eDP 内屏 · DCN 3.1.4 (120 Hz)"]
  bringup --> gpu[("AMD Radeon 780M (gfx1103)")]

  smc["SMCPhxSensor.kext (26 SMC 键)<br/>+ PhxCPPC.kext (OEM DYTC)"] -.->|"VirtualSMC / ACPI"| host["macOS 温控与功耗管理"]
  nmtrust["NMTrust.kext + NMTrustList.kext"] -.->|"严格 AMFI CDHash 白名单"| plugin
  ops["tools/nullarc-ctl"] -.->|"doctor · diag · swap · trust-sync · OTA"| plugin
```

### 核心组件

| 组件 | 安装位置 | 源码目录 | 职责 |
|---|---|---|---|
| **`PhxBringup.kext`** (v2) | OpenCore `EFI/OC/Kexts` | [`src/phxbringup/v2`](src/phxbringup/v2)、[`src/phxbringup/core`](src/phxbringup/core) | 内核态 PSP 固件暂存与 MES/KIQ 启动（selector 128/129，免 `phxdebug=1`）、进程隔离 GPUVM、4 GiB UMA 显存池、CSPRNG `SurfaceShare`、SMU 13.0.4 STAPM/STT 遥测、12 KiB 只读日志环与 VCN 4.0.2 引擎（`kKextBuild=36`）。 |
| **`PhxAccel.kext`** (0.3) | AuxKC（`/Library/Extensions`） | [`src/phxaccel`](src/phxaccel) | `NMXAccel` IOAccelerator、`PhxAMDFB` 第 3 层异步零拷贝显示、BAR0 128 KiB VRAM 硬件光标、10-bit SDR 动态开关、背光状态机、EDID 面板尺寸与 `PhxAGDC`。 |
| **`NMTrust.kext` + `NMTrustList.kext`** | OpenCore `EFI/OC/Kexts` + AuxKC | [`src/nmtrust`](src/nmtrust) | Lilu 插件，挂钩 `mac_file_check_library_validation` 与 `mac_file_check_mmap`，仅放行根属目录内已校验 CDHash 的驱动二进制，系统全局保留严格 AMFI。 |
| **`SMCPhxSensor.kext`** (1.2.1) | OpenCore `EFI/OC/Kexts` | [`src/smcphx`](src/smcphx) | 只读 VirtualSMC 传感器插件，通过 SMN 与 RAPL RDMSR 暴露 26 个 Zen 4 温度、功耗与风扇键（零 `wrmsr`）。 |
| **`PhxCPPC.kext`** (1.0.4) | OpenCore `EFI/OC/Kexts` | [`src/phxcppc`](src/phxcppc) | 有界 CPPC 睿频/EPP 调控与白名单 OEM DYTC 模式切换（`DUAP` / `DUPF` / `DUBT`）。 |
| **`NVMTLDriver.bundle`** | `CoreTypes/.../PhxGPU`（软链至 `/Library/GPUBundles`） | [`src/nmplugin`](src/nmplugin) | Metal-over-RADV 插件 + 可选原生 GFX11 计算（P0–P3）、渲染 G2（多遍 RTT、窗口呈现、混合 CB）、HWRT 可变描述符、校验缓存、Wave32 NN 互锁、`app-profiles.conf` 与自动 GUI VCNVT 注入。 |
| **`libnullarc_air_nir.dylib`** | `PhxGPU/nvmtl` | [`tools/stage3_air_nir_poc`](tools/stage3_air_nir_poc)、[`src/nmplugin/nvmtl_air_nir_abi.h`](src/nmplugin/nvmtl_air_nir_abi.h) | 独立可选的 Stage 3 AIR → NIR → ACO 编译器（Graphics ABI v2：6 个导出 C 符号、3 个 `/usr/lib` 依赖），支持 GFX11 Wave32 计算与图形 VS/PS 着色器。 |
| **`libphxvcnvt.dylib`** | `PhxGPU/nvmtl`（内嵌于 bundle） | [`src/vcn`](src/vcn)、[`src/vcn_plugin_bundle`](src/vcn_plugin_bundle) | VCN 4.0.2 VideoToolbox 硬件解码器（H.264 / HEVC / Main10 / AV1）与编码器（H.264 / HEVC / Main10 P010）。 |
| **`libvulkan_radeon.dylib`** | `PhxGPU/nvmtl` | Mesa + [`mesa-patches-phoenix`](mesa-patches-phoenix) | 面向 `gfx1103` 的 Mesa RADV（Darwin winsys 与完整 `DEVICE_LOCAL` 显存堆）。 |
| **`tools/nullarc-ctl`** | CLI / LaunchDaemons | [`tools/nullarc-ctl`](tools/nullarc-ctl)、[`tools/nullarc_ctl`](tools/nullarc_ctl) | 纯 Python 3 标准库运维 CLI（`preflight`、`setup`、`oc-patch`、`doctor`、`diag`、`ota-check`、`reseal`、`trust-sync`、原子 `swap`/`rollback`、`install`/`unpatch`/`repatch`、`daemon-consolidate`、`menu`）。 |

> `libnvmtl_translate.dylib`（Metal AIR → SPIR-V，LGPL-3.0，基于 `metal2vulkan`）随 NullMoth 插件预编译分发。`NVMTL` 前缀同样沿袭自 NullMoth，本项目并非 NVIDIA 驱动。

---

## 硬件兼容性

完整 PCI ID、固件版本与实机支持分级见 **[硬件兼容列表（`docs/HCL.md`）](docs/HCL.md)**。

| 分级 | GPU / APU | PCI ID | 当前状态 |
|---|---|---|---|
| **Tier 1 · 已实机验证** | AMD Radeon 780M（Hawk Point · Ryzen 7 8845H） | `0x1002:0x1900`（`gfx1103`） | macOS Tahoe 26 主要实机基线（120 Hz eDP、严格 AMFI、VCN 4.0.2、原生 GFX11）。 |
| **Tier 1 · 架构匹配** | AMD Radeon 780M（Phoenix1 · Ryzen 7 7840HS/U） | `0x1002:0x15bf`（`gfx1103`） | 同源 IP 组合（`GC 11.0.1 / DCN 3.1.4 / VCN 4.0.2 / SMU 13.0.4`），部署前核对主机白名单。 |
| **Tier 2 / 3 · 实验与规划** | Radeon 760M / 740M / 890M / RX 7000 | 见 [docs/HCL.md](docs/HCL.md) | 已录入 `src/common/phx_hw_profiles.c`，完成实机点亮前默认 fail-closed。 |
| **不支持** | 非 RDNA 3/3.5 显卡或 256 MiB Small-BAR 独显 | — | 不支持。 |

---

## 快速开始

### 1. 下载与校验

前往 **[Releases](https://github.com/AgnoyZ/nullarc/releases/latest)** 下载 `nullarc-v0.13.0-macos26-x86_64.tar.gz` 与 `SHA256SUMS.txt`，校验完整性后解压：

```sh
shasum -a 256 -c SHA256SUMS.txt
tar -xzf nullarc-v0.13.0-macos26-x86_64.tar.gz
```

偏好可审计的一键引导（下载、严格校验 `SHA256SUMS.txt`、解压、仅 dry-run）？

```sh
curl -fsSL https://raw.githubusercontent.com/AgnoyZ/nullarc/main/scripts/install.sh -o nullarc-install.sh
less nullarc-install.sh          # 运行前先审阅
bash nullarc-install.sh          # 校验 SHA256SUMS.txt，然后运行只读 dry-run setup
bash nullarc-install.sh --menu   # 或启动交互式菜单
```

### 2. 引导式 `setup`（先 `--dry-run`，再 `--apply`）

**自包含 `v0.14.0+` 发布包**会在归档根目录自带 `./nullarc-ctl` 与 `./install.sh`（无需克隆仓库）。当前已发布的 **`v0.13.0` 归档**尚未内置 CLI——请从仓库检出并加 `--release-dir` 运行：

```sh
# v0.14.0+ 自包含归档：
sudo ./nullarc-ctl setup --dry-run
sudo ./nullarc-ctl setup --apply

# 当前 v0.13.0 归档（从仓库检出）：
sudo tools/nullarc-ctl setup --release-dir /path/to/nullarc-v0.13.0-macos26-x86_64 --dry-run
sudo tools/nullarc-ctl setup --release-dir /path/to/nullarc-v0.13.0-macos26-x86_64 --apply

# 在同一次流程中修补 OpenCore EFI（自包含归档）：
sudo ./nullarc-ctl setup --efi /Volumes/EFI --dry-run
sudo ./nullarc-ctl setup --efi /Volumes/EFI --apply
```

### 3. 修补 OpenCore EFI（`oc-patch`）

```sh
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --dry-run
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --apply
```

`oc-patch` 会把 `NMTrust.kext` 紧排在 `Lilu.kext` 之后，启用 `PhxBringup.kext`（`MinKernel 25.0.0`）与 `SMCPhxSensor.kext`，禁用 `AMFIPass.kext`，把 `boot-args` 设为 `phx780m=1 phx_uma_vram=2`（严格 AMFI、无 `phxdebug=1`），设置 `csr-active-config = 03080000`（`0x803`），配置 `NVRAM → Delete`，并设置 `SecureBootModel = Disabled`——全部先输出 `--dry-run` 差异，带备份、`plutil -lint` / `ocvalidate` 校验与原子替换。手动速查表见 **[docs/INSTALL.md](docs/INSTALL.md)**。

### 4. 重启与验证（一条命令）

```sh
sudo reboot
./nullarc-ctl doctor          # HEALTHY：PASS=… WARN=0 FAIL=0
./nullarc-ctl menu            # 或交互式引导菜单
```

> [!IMPORTANT]
> **必须遵守的安全红线**
> - **严格原子替换：** 绝不可原地覆盖或对正在运行的 `/System/.../NVMTLDriver.bundle` 执行 `codesign`（会直接导致 WindowServer `SIGBUS`）。务必在暂存区签名后通过 `tools/nullarc-ctl swap`（`renamex_np(RENAME_SWAP)`）原子切换。
> - **保留 `nvrm610.conf` 硬链 inode：** 修改 `nvrm610.conf` 必须原地写入（`O_WRONLY | O_TRUNC`），维持 `/Library/GPUBundles/nvmtl/` 与 `CoreTypes/.../PhxGPU/nvmtl/` 的同一硬链 inode。
> - **保持严格 AMFI 与 AuxKC 完整：** **不要**启用 `AMFIPass.kext` 或 `amfi=0x80` / `amfi_get_out_of_my_way=0x1`。每次重签驱动/dylib 后使用 `tools/nullarc-ctl trust-sync` 更新 `NMTrustList.kext` 并重建 AuxKC（保留全部 5 个必需 kext，绝不把 `PhxBringup.kext` 放进 AuxKC）。
> - **锁定 `kKextBuild=36` 并重封 `boot-args`：** `PhxV2Tables.h` 必须保持 `kKextBuild=36`；修改任何 `boot-args` 后务必执行 `tools/nullarc-ctl reseal`（或 `setup --efi`）同步更新 `startup-config.{m2,trial}.json` 的 `boot_args_sha256`。
> - **保持 Wave32 硬互锁：** 严禁对 Apple NN/MPS 负载关闭 `NVMTL_COMPUTE_WAVE_SIZE=32` 与 `RADV_PERFTEST=cswave32` 互锁（Wave64 simdgroup barrier 会直接锁死 RDNA 3）。

> [!NOTE]
> **所有变更命令均默认 `--dry-run`**（`setup`、`oc-patch`、`reseal`、`trust-sync`、`swap`、`rollback`、`unpatch`、`repatch`、`install`、`daemon-consolidate`）。完整安装细节、手动 EFI 参考、恢复与 OTA 流程：**[docs/INSTALL.md](docs/INSTALL.md)** / **[docs/INSTALL_ZH.md](docs/INSTALL_ZH.md)** · **[统一 CLI（`nullarc-ctl`）](docs/NULLARC-CTL.md)**。

---

## 构建与离线测试

### 编译各组件

需要 macOS、Xcode Command Line Tools 与 [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK)：

```sh
# 内核扩展
sh src/phxbringup/v2/build.sh /path/to/MacKernelSDK   # PhxBringup.kext (v2, kKextBuild=36)
sh src/phxaccel/build.sh /path/to/MacKernelSDK        # PhxAccel.kext (0.3)
sh src/nmtrust/build.sh /path/to/MacKernelSDK         # NMTrust.kext (1.0.0, Lilu 插件)
sh src/smcphx/build.sh /path/to/MacKernelSDK          # SMCPhxSensor.kext (1.2.1, VirtualSMC 插件)
sh src/phxcppc/build.sh /path/to/MacKernelSDK         # PhxCPPC.kext (1.0.4)

# 用户态 Metal 与 VideoToolbox 驱动
sh src/nmplugin/build.sh /path/to/Vulkan-Headers/include   # NVMTLDriver.bundle
sh src/nmplugin/build-phxvcnvt.sh                          # libphxvcnvt.dylib

# 可选：Stage 3 AIR -> NIR -> ACO 编译器 dylib（需外部 Mesa 构建目录）
MESA_DIR=/path/to/mesa MESA_BUILD=/path/to/mesa/build sh tools/stage3_air_nir_poc/build_dylib.sh
```

### 离线 CI 与回归测试

所有离线套件均为纯 CPU 确定性测试（零 GPU 派发、零宿主修改），并以 `nice -n 15` 降权运行：

```sh
# 全量 79 套离线 CI（覆盖 core、security、native compute/render、Stage 3、VCN、winsys、privacy）
python3 -B tools/nullarc_offline_ci.py --jobs 2

# 常用专项测试
make test                 # 核心驱动、PMF、sysctl OID 容量与 surface 套件
make test-security        # NMTrust 策略、CSPRNG、safe_fopen、Wave32 与描述符守卫
make check-wave18b        # Wave 18B 多遍清屏、SceneKit 诊断与 FC 加固套件
make test-nullarc-ctl     # 统一运维 CLI 隔离沙箱单测

# 仓库与 diff 隐私 / PII 静态审计
python3 -B .github/scripts/privacy_audit.py
```

---

## 文档导航

| 分类 | 核心文档 |
|---|---|
| **安装与运维** | [安装指南](docs/INSTALL.md) · [安装指南（中文）](docs/INSTALL_ZH.md) · [可审计引导脚本（`scripts/install.sh`）](scripts/install.sh) · [统一 CLI（`nullarc-ctl`）](docs/NULLARC-CTL.md) · [OTA 与无缝升级](docs/SEAMLESS-UPGRADE-AND-OTA.md) · [v2 启动契约](docs/V2-STARTUP.md) · [发版流程](docs/RELEASE-PROCESS.md) |
| **硬件与兼容** | [硬件兼容列表（HCL）](docs/HCL.md) · [应用兼容矩阵](docs/APP-COMPAT-MATRIX.md) · [基准看板](docs/BENCHMARK-DASHBOARD.md) · [已知限制](KNOWN_ISSUES.md) · [问题记录](BUGS.md) |
| **原生 Metal（G2 与计算）** | [原生渲染 G2 3D 管线](docs/NATIVE-RENDER-G2-3D-PIPELINE.md) · [多遍 RTT 管线](docs/NATIVE-RENDER-MULTIPASS-PIPELINE.md) · [Wave 18B 集成报告](docs/wave18b-integration.md) · [原生计算后端](docs/NATIVE-COMPUTE-BACKEND.md) · [P0 零拷贝](docs/NATIVE-COMPUTE-ZEROCOPY.md) · [P3 CP-DMA Blit](docs/NATIVE-COMPUTE-P3-BLIT.md) |
| **Stage 3 AIR → NIR → ACO** | [Graphics ABI v2](docs/STAGE3-AIR-NIR-GRAPHICS-ABI-V2.md) · [图形 VS/PS 前端](docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md) · [Wave 18B FC 毕业评估](docs/wave18b-fc-readiness.md) · [Phase 5C 实机编译器](docs/STAGE3-AIR-NIR-PHASE5C.md) |
| **内核、安全与功耗** | [免 `phxdebug=1` 内核自举](docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md) · [严格 AMFI 与 NMTrust](docs/ITEM48-SECURITY-AUDIT-AND-NMTRUST.md) · [PhxBringup 日志环与拒批计数](docs/ITEM268-PHXBRINGUP-LOGRING-AND-PT-REFUSAL.md) · [SMU 13.0.4 STAPM/STT 与 DYTC](docs/ITEM267-STAPM-CLIFF-AB-AND-PMF-FIX.md) · [SMCPhxSensor 传感器](docs/SMCPHX-SENSOR.md) |
| **显示、VCN 与 AI** | [DCN 3.1.4 零拷贝](docs/BUILD36-DCN-ZC.md) · [10-bit SDR 边界](docs/ITEM47-10BIT-HDR10-BOUNDARY.md) · [VCN 4.0.2 动态 GPUVM](docs/VCN-GPUVM-DYNAMIC-BO-DESIGN.md) · [按进程同步配置](docs/NVMTL-APP-PROFILES.md) · [Wave32 本地 AI](tools/ai/README.md) · [光追探针](tools/rtprobe/README.md) |
| **发行说明** | [v0.13.0](docs/RELEASE-v0.13.0.md) · [v0.12.0](docs/RELEASE-v0.12.0.md) · [v0.11.0](docs/RELEASE-v0.11.0.md) · [v0.10.0](docs/RELEASE-v0.10.0.md) · [v0.8.0](docs/RELEASE-v0.8.0.md) |

---

## 路线图与发布历史

详细里程碑见 [docs/roadmap.md](docs/roadmap.md)。

| 阶段 | 重点目标 | 状态 |
|---|---|---|
| **Wave 18C** | 攻克 SceneKit 1x 剩余原生阻塞链（`RGBA32Float` 2DArray、`texture3d/cube` 门禁、`PS SPI_BARYC_CNTL`）并评估 `FC` / `GFX_TEX_EXT` 毕业。 | 🚧 进行中 |
| **Wave 19** | GFX11 tiled 4x MSAA 原生渲染与 Resolve（`SW_64KB_R_X/S_X/D_X`、`SQ_RSRC_IMG_2D_MSAA`）。 | 📋 规划中 |
| **功耗与韧性** | 默认安全的 GFXOFF / SDMA0 空闲驻留策略与 GPU 挂起隔离韧性加固。 | 📋 规划中 |
| **硬件泛化** | 推进更多 RDNA 3 / RDNA 3.5 型号实机点亮（`760M`、`740M`、`890M`、`RX 7000`）。 | 📋 规划中 |
| **暂缓范围** | 外接显示器（HDMI / USB-C DP 多屏）与 S0ix 系统睡眠/唤醒。 | ⏸️ 暂缓 |

<details>
<summary><b>版本演进时间线（<code>v0.4.0</code> → <code>v0.13.0</code> + <code>main</code>）</b></summary>

- **`v0.13.0` 之后（`main` Wave 18B，PR #233–#237）：** Multipass G0 清屏前缀闭环、per-draw Set-0 纹理/采样器表、SceneKit 32 槽位稀疏缓冲重映射（`vbuf_slot_oob` 清零）、多类型 `fc_matrix` 实机位精确、**Wave 17 10 场景覆盖矩阵 10/10 全量原生零回退**。
- **[`v0.13.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.13.0)（Waves 15–18A，PR #205–#232）：** G2 同 CB 多遍 RTT 默认开启、真实应用 `135/135` 原生 draw、混合 Render+Blit CB、MTKView `8/8` 原生、Wave 18A 精确性修复（`point_sprite_coord` / `vfmt_matrix` / `fc_true`）、`PhxBringup 2B1E2E5B` 12 KiB 日志环 + 9 项 SMU13 STT sysctl、`PhxCPPC 1.0.4` OEM DYTC、RADV 恢复完整 `4800 MiB` 显存堆。
- **[`v0.12.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.12.0)（Waves 10–14E，PR #182–#204）：** 60 帧原生渲染与窗口呈现、4 阶段 `VMIDB_SHARED` E2E、G2 20 场景覆盖、`SurfaceShare` 零泄漏闭环、Graphics ABI v2（`libnullarc_air_nir.dylib` 6 导出）、`SMCPhxSensor 1.2.1`（26 键）。
- **[`v0.8.0` – `v0.11.0`](https://github.com/AgnoyZ/nullarc/releases)（Waves 6–9A）：** 原生渲染 G0 → G0.5 → G1 WindowServer 2D 合成 → G2 3D 管线、VCN 4.0.2 动态 GPUVM BO、GFX11 复位韧性加固、浏览器视频硬解接管。
- **[`v0.5.0` – `v0.7.0`](https://github.com/AgnoyZ/nullarc/releases)：** 免 `phxdebug=1` 全内核态 PSP/MES 自举、最小 SIP `0x803`、`SMCPhxSensor.kext`、原生计算 P0 零拷贝与 P1–P3、Stage 3 AIR → NIR → ACO 编译器、统一运维 CLI `tools/nullarc-ctl`。
- **[`v0.4.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.4.0)：** 120 Hz DCN 3.1.4 第 3 层异步零拷贝、BAR0 VRAM 硬件光标、10-bit SDR、VCN 4.0.2 VideoToolbox 硬解硬编、严格 AMFI（`NMTrust.kext` + `NMTrustList.kext`）。

</details>

---

## 命名由来

**null + arc**：原本不存在之驱动的空集符号（`∅`），其圆环破开延展成一道连接 AMD RDNA 3 硬件与 Apple Metal API 的弧线。品牌规范见 [assets/brand/README.md](assets/brand/README.md)。

## 参与贡献

提交 Pull Request 前请先阅读 **[AGENTS.md](AGENTS.md)**。所有提交需保证离线 CI 全绿（`tools/nullarc_offline_ci.py`）、`.github/scripts/privacy_audit.py --diff origin/main` 零违规，并严格区分离线验证与实机验收边界。

## 许可证与致谢

本项目按模块适用不同许可证，详情见 [LICENSE](LICENSE)、[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) 与 [LICENSES/](LICENSES)：

| 模块范围 | 许可证 |
|---|---|
| nullarc 原创代码（`src/phxbringup`、`src/nmtrust`、`src/smcphx`、`src/phxcppc`、`src/vcn`、`tools/phxctl`、`tools/installer`、`tools/nullarc_ctl`、`tools/stage3_air_nir_poc` 等） | **MIT** 或 **GPL-2.0-only**（任选其一） |
| 源自 NullMoth 的 macOS 驱动模块（`src/phxaccel`、`src/nmplugin`、`tools/nvmtl-patches`） | **PolyForm Noncommercial 1.0.0**（禁止商业使用） |
| Mesa / RADV 补丁（`mesa-patches-phoenix`） | **MIT** |
| 发布包附带的预编译依赖（`libnvmtl_translate.dylib`、LLVM、AMD 固件） | **LGPL-3.0**、Apache-2.0（含 LLVM Exception）及 AMD 固件声明 — 见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) |

本项目 fork 并基于 **[luuumi-dev/nullarc](https://github.com/luuumi-dev/nullarc)** 演进，致谢 Linux `amdgpu` 团队、**Mesa**、**NullMoth**、**[Cobalt64](https://cobalt64.com)**、**[Acidanthera](https://github.com/acidanthera)** 与 **AMD-OSX** 社区。
