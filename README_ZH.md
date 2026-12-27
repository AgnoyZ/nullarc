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
  <a href="README.md">English</a> · <b>简体中文</b> · <a href="README_RU.md">Русский</a>
</p>

</div>

---

## 核心亮点

- **120 Hz Metal 桌面与零拷贝显示管线** — WindowServer 在 Radeon 780M 上通过 DCN 3.1.4 实现第 3 层异步零拷贝扫描输出、HiDPI 缩放 `SurfaceShare`、BAR0 128 KiB 物理 VRAM 双缓冲硬件光标、可选 10-bit SDR（`ARGB2101010`）以及熄屏/切换模式后的 eDP 亮度精确恢复。
- **双路径 Metal 执行：Mesa RADV + 原生 GFX11** — `v0.14.0` 保留的 `v0.13.0` 载荷提供生产级 Metal-over-Vulkan（Mesa RADV）路径（硬件光追 `512/512` 命中、持久校验着色器缓存、按应用同步策略），并包含可选 **原生 GFX11 PM4 + AIR → NIR → ACO** 后端（`libnullarc_air_nir.dylib`），已在实机验证原生计算、混合 Render+Blit CB、同 CB 多遍 RTT、窗口呈现，以及 Wave 17/18B 覆盖率矩阵 **10/10 全量原生（0 次 RADV 回退）**。生产环境的冷 AIR 解码仍使用随包 `air-runtime/libLLVM.dylib`。
- **VCN 4.0.2 VideoToolbox 硬件编解码** — 支持 H.264、HEVC 8-bit / Main10 P010 与 1080p AV1 硬件解码，以及 H.264 / HEVC 8-bit & Main10 P010 硬件编码，运行在 128 MiB 高 UMA 相干 arena（并支持可选动态 GPUVM BO）上，系统 GUI 无感自动注入（自动排除 WindowServer）。
- **免 `phxdebug=1` 全内核态自举与严格 AMFI** — PSP 固件暂存与 MES/KIQ 启动由 `PhxBringup.kext`（`kKextBuild=36`，selector 128/129）在内核态直接完成，配合最小运行时 SIP（`0x803`）与 `NMTrust.kext` + AuxKC `NMTrustList.kext` 的 CDHash + 根属路径白名单，**无需 `AMFIPass.kext` 与 `amfi=0x80`**。
- **Zen 4 温控、功耗与内核可观测性** — `SMCPhxSensor.kext` 只读发布 26 个 AppleSMC 键（零 `wrmsr`）；`PhxBringup` 内置 12 KiB root 只读内核日志环（`phx_log_dump`）与 SMU 13.0.4 STAPM/STT 遥测；`PhxCPPC.kext` 提供白名单 OEM DYTC 性能模式切换。
- **自包含 `v0.14.0` 安装器（保留 `v0.13.0` 二进制）** — 发布归档根目录新增 `./nullarc-ctl`、根目录 `./install.sh`（`./nullarc-ctl setup "$@"` 薄封装，默认 `--dry-run`）、随包 `tools/nullarc_ctl/`（含 `transaction.py`）与 `tools/security/gen-cdhash-manifest.py`。全部 56 项保留的 `v0.13.0` 载荷记录逐字节一致；`v0.14.0` 仅完成离线验证，不作实机硬件声明。
- **原子安全运维与离线 CI** — `tools/nullarc-ctl` 默认 `--dry-run`，通过 `renamex_np(RENAME_SWAP)` 原子切换 Metal 驱动、守护 AuxKC 5-kext 完整性、写入持久 fsync 备份并支持自动逆序回滚与恢复命令；配套纯 CPU 确定性离线 CI 运行器（`tools/nullarc_offline_ci.py --list` 动态列出当前套件目录）与隐私/PII 审计器。

---

## 功能状态矩阵

> **验证范围**　下表的实机结果来自 `v0.14.0` 沿用的 `v0.13.0` 驱动。新版安装器和 `main` 的独立 Native Metal 路径分别做了离线测试。发布包尚未包含这条独立路径。

| 子系统 | 状态 | 实机已验证能力与诚实边界 |
|---|---|---|
| **内核自举与安全** | ✅ 实机验收 | 免 `phxdebug=1` 内核态 PSP/MES 启动（`kKextBuild=36`）、`boot_args_sha256` 密封校验、最小 SIP `0x803`、严格 AMFI（`NMTrust` + `NMTrustList`）。 |
| **DCN 3.1.4 120 Hz 显示** | ✅ 实机验收 | 第 3 层异步零拷贝翻转、HiDPI `SurfaceShare`、BAR0 128 KiB VRAM 硬件光标、亮度状态机恢复、可选 10-bit SDR（`debug.phxfb_10bit`）。 |
| **Metal over Mesa RADV** | ✅ 实机验收 | 日常桌面与 3D 应用、`NVC1`/`ag1`/`vkpipe1` 校验缓存、硬件光追（`VK_DESCRIPTOR_TYPE_MUTABLE_EXT`）、完整 `4800 MiB` 显存堆、Wave32 计算硬互锁、`app-profiles.conf`。 |
| **原生 GFX11 计算与 Blit** | 🧪 Opt-In · 实机验收 | `NVMTL_COMPUTE_BACKEND=native`：VMID-B 深度 16 异步管线、P0 零拷贝（对比 RADV 提速 `1.50–1.63×`）、P1 MEC 间接派发、P2 2D 纹理、P3 MEC CP-DMA Blit 与混合 CB。 |
| **原生 GFX11 渲染 G2** | 🧪 Opt-In · 实机验收 | `NVMTL_RENDER_G2=1`：同 CB 多遍 RTT 默认开启、真实应用 `135/135` 原生 draw、MTKView `8/8` 原生、窗口呈现（`surfshare_live_end=0`），`FC=1 GFX_TEX_EXT=1` 下 Wave 17/18B 达成 **10/10 原生 / 0 回退**。 |
| **Native Metal (`main`)** | 🧪 仅离线验证 | 严格 AIR 路径已接入有限的计算和渲染子集，覆盖解码、管线创建和命令准备。默认关闭。 |
| **Stage 3 AIR → NIR → ACO** | 🧪 Opt-In · 实机验收 | 可选 `libnullarc_air_nir.dylib`（Graphics ABI v2：6 导出符号 / 3 个 `/usr/lib` 依赖）：覆盖计算与图形 VS/PS、tiled depth（`SW_64KB_Z_X`）与多类型 `fc_matrix` 位精确；在保留的 `v0.13.0` 载荷中 `FC` / `GFX_TEX_EXT` 保持 exact-`"1"` 可选启用。重新构建需要外部 Mesa 构建目录；生产冷 AIR 解码仍使用随包 LLVM 运行时（不声明独立运行）。受限 `#269` 测试仅离线、使用手写测试夹具（无 Mesa 时只跑元数据检查；仅当设置 `MESA_DIR`/`MESA_BUILD` 时编译前端）。 |
| **VCN 4.0.2 VideoToolbox** | ✅ 实机验收 | H.264 / HEVC / Main10 P010 / 1080p AV1 硬解；H.264 / HEVC 硬编；系统 GUI 自动注入（`NVMTL_VCNVT=1`）。VP9 受 macOS x86_64 VT broker `-12906` 系统边界限制；B 帧编码暂缓。 |
| **功耗、传感器与日志环** | ✅ 实机验收 | `SMCPhxSensor` 1.2.1（26 个只读 SMC 键，0 `wrmsr`）、`PhxBringup` 12 KiB 日志环 + `phx_log_dump`、SMU 13.0.4 STAPM/STT sysctl、`PhxCPPC` 1.0.4 OEM DYTC（`DUPF`）。空闲 GFXOFF 保持可选关闭（`debug.phx_gfxoff=0`）。 |
| **SceneKit 1x 与 4x MSAA** | 🚧 推进中 / 延后 | SceneKit 1x 当前通过 RADV 回退渲染；剩余原生阻塞（`air.arg_unused` / 稀疏缓冲槽位、Managed VMID-B 后备、shadow-diff 一致性、`PS SPI_BARYC_CNTL`）保持离线跟踪，不作新的实机声明；4x MSAA 保持 fail-closed（`0x400`/`0x800`）留待 Wave 19。 |
| **外接显示器与 S0ix 睡眠** | ⏸️ 暂缓 | 外接 HDMI / USB-C DP 多屏热插拔与 S0ix 睡眠唤醒暂缓推进。 |

> [!NOTE]
> **验证边界声明：** 离线测试（ASan/UBSan C/C++ 单测与 Python 套件）绝不代表实机验收。上表所有标注 **实机验收** 的行均指保留的 `v0.13.0` 载荷在真机 Radeon 780M 上的历史验收（零 GPU 故障、零 `device_lost` 及 `tools/nullarc_health_check.py --strict` **8/8 PASS**），不构成对 `v0.14.0` 新安装器代码的实机验证声明。

<details>
<summary><b>当前实机验证参考基线（<code>v0.13.0</code> + <code>main</code> Wave 18B；历史记录，未针对 <code>v0.14.0</code> 重新实机验证）</b></summary>

- **参考主机：** Lenovo ThinkBook 16 G6+ AHP — AMD Ryzen 7 8845H（Hawk Point，Zen 4）、**Radeon 780M**（`0x1002:0x1900`，`gfx1103`，GC 11.0.1 / DCN 3.1.4 / VCN 4.0.2 / SMU 13.0.4）、2560×1600 @ 120 Hz eDP、macOS Tahoe 26（`Darwin 25`，`x86_64`），严格 AMFI + 最小 SIP `0x803`。
- **最新正式发布：** [`v0.14.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.14.0)（2026-12-26，标记提交 `7de0bfa`，PR #267）——基于保留 `v0.13.0` 载荷的自包含事务化安装器；68 条 manifest 记录（66 个普通文件 + 2 个符号链接），56/56 项 `v0.13.0` 载荷记录逐字节一致，纯净 9-CDHash `NMTrustList.kext`；**仅离线验证**（144 项测试，含 32 项安装器事务测试，以及可复现性、隐私审计、安全解压），**不作任何实机硬件验证声明**。详见上方 GitHub 发行说明链接。
- **历史发布基线：** [`v0.13.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.13.0)（Waves 15–18A，`02892a1e`，发行包内置纯净 9-CDHash `NMTrustList.kext`，56/56 `MANIFEST` 校验通过）。`v0.14.0` 归档逐字节保留这些二进制；实机证据继承自 [docs/RELEASE-v0.13.0.md](docs/RELEASE-v0.13.0.md)，未针对 `v0.14.0` 重新实机验证。
- **历史 `main` 实机验收（Wave 18B，`0bde7dfc`）：**
  - `NVMTLDriver.bundle`（`4220FE42`）、`libnullarc_air_nir.dylib`（`E9C202C9`，6 导出 / 3 个 `/usr/lib` 依赖）
  - `PhxBringup.kext` v2（`2B1E2E5B`，`kKextBuild=36`，181/256 sysctl OID，`phx-debug=No`）、`PhxAccel.kext` 0.3（`FCEA4C07`）、`NMTrust.kext` 1.0.0（`E5E800F4`）、`SMCPhxSensor.kext` 1.2.1（`C2B91AF3`）、`PhxCPPC.kext` 1.0.4（`48ED9675`）
  - 41 轮带安全门禁实机测试 **82/82 `GATE_OK`**、**0** GPU 故障 / **0** `device_lost` / **0** `mem_ref_pt`、`phx_log_dump` 0 内核错误、`nullarc_health_check.py --strict` **8/8 PASS**；该轮运行时离线 CI 为全绿（当前动态套件目录可通过 `python3 -B tools/nullarc_offline_ci.py --list` 查询）。
- **主线独立 Native Metal**　在 [#282](https://github.com/AgnoyZ/nullarc/pull/282) 合入时，**107/107 套离线回归测试通过**。该数字统计测试套件。真实 Apple AIR 覆盖率与 GPU 像素回读仍待验证。

</details>

---

## 系统架构

### 已发布驱动（`v0.14.0`）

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
| **`libnullarc_air_nir.dylib`** | `PhxGPU/nvmtl` | [`tools/stage3_air_nir_poc`](tools/stage3_air_nir_poc)、[`src/nmplugin/nvmtl_air_nir_abi.h`](src/nmplugin/nvmtl_air_nir_abi.h) | 可选 Stage 3 AIR → NIR → ACO 编译器 dylib（Graphics ABI v2：6 个导出 C 符号、3 个 `/usr/lib` 依赖），支持 GFX11 Wave32 计算与图形 VS/PS 着色器；重新构建需要外部 Mesa 构建树（8 个预构建静态库）。 |
| **`libphxvcnvt.dylib`** | `PhxGPU/nvmtl`（内嵌于 bundle） | [`src/vcn`](src/vcn)、[`src/vcn_plugin_bundle`](src/vcn_plugin_bundle) | VCN 4.0.2 VideoToolbox 硬件解码器（H.264 / HEVC / Main10 / AV1）与编码器（H.264 / HEVC / Main10 P010）。 |
| **`libvulkan_radeon.dylib`** | `PhxGPU/nvmtl` | Mesa + [`mesa-patches-phoenix`](mesa-patches-phoenix) | 面向 `gfx1103` 的 Mesa RADV（Darwin winsys 与完整 `DEVICE_LOCAL` 显存堆）。 |
| **`tools/nullarc-ctl`** / **`./nullarc-ctl`** | CLI / LaunchDaemons（`v0.14.0+` 归档根目录 `./nullarc-ctl` + `./install.sh`） | [`tools/nullarc-ctl`](tools/nullarc-ctl)、[`tools/nullarc_ctl`](tools/nullarc_ctl) | 纯 Python 3 标准库运维 CLI（`preflight`、事务化 `setup`、`oc-patch`、`doctor`、`diag`、`ota-check`、`reseal`、`trust-sync`、原子 `swap`/`rollback`、`install`/`unpatch`/`repatch`、`daemon-consolidate`、`menu`）；根目录 `./install.sh` 是 `setup "$@"` 的薄封装。 |

> `libnvmtl_translate.dylib`（Metal AIR → SPIR-V，LGPL-3.0，基于 `metal2vulkan`）随 NullMoth 插件预编译分发。`NVMTL` 前缀同样沿袭自 NullMoth，本项目并非 NVIDIA 驱动。

### 独立 Native Metal 目标架构

`NVMTLDriver.bundle` 是实现 Metal API 的用户态驱动。发布版默认走 RADV，冷启动解码 AIR 仍使用 `air-runtime/libLLVM.dylib` 或 `air-opt`。下图展示独立路径的目标架构。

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

**截至 2L 的离线验证**　手写位码样例覆盖缓冲区读取、加法和写回，以及从顶点缓冲区读取位置的三角形。测试检查 Mesa NIR/ACO 产物、Objective-C 管线创建和 PM4 命令准备。三角形覆盖范围由 CPU 参考实现核对。真实 Apple 编译器生成的 AIR 和端到端 GPU 执行仍待验证。

[2I 计算管线](docs/item323-air-compute-capture.md) · [2J Apple AIR 验证](docs/item324-air-real-compute-acceptance.md) · [2K 渲染管线](docs/item325-air-render-capture.md) · [2L 三角形](docs/item326-air-triangle.md)

**验收标准**　完整驱动的构建和运行必须零依赖 `metal2vulkan`、Vulkan 运行时（包括 RADV 和 Turnip）及 `libLLVM`。检查静态构建输入、直接和传递链接、动态加载及回退路径。在这些依赖均不存在的环境下，实机核对计算结果和渲染像素。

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

### 1. 前置条件与恢复检查

任何实际变更前，请先准备回滚路径并确认兼容性：

- **受支持主机：** Radeon 780M（`gfx1103`；`0x1002:0x1900` 已实机验证，`0x1002:0x15bf` 架构匹配）、macOS Tahoe 26（`x86_64`），通过 OpenCore 引导且已可用的 `Lilu.kext` 与 `VirtualSMC.kext`。
- **备份：** 保留可启动 USB 版当前 EFI 备份，以及 `/Library/Extensions` 与 `/Library/KernelCollections/AuxiliaryKernelExtensions.kc` 的时间戳副本。
- **可选 EFI 挂载：** 仅在使用 `setup --efi` 或 `oc-patch` 时，将 OpenCore EFI 挂载到显式挂载路径（例如 `/Volumes/EFI`）。
- **恢复警告：** `setup --apply` 是事务化的，在首次实际变更前会创建持久备份快照（默认位于 `/private/var/db/nullarc-ctl/setup-backups/setup-<timestamp>-<pid>/`）。旧版已失败且无持久备份的安装（例如历史 `--aux-path` 半失败，或旧驱动已删除且无备份）**无法**自动回滚；不要盲目重试 `setup`，也不要指望重启能修复半应用状态。

### 2. 下载与校验（`v0.14.0`）

在全新的私有目录中下载、逐一校验 `SHA256SUMS.txt` 中列出的全部文件、解压并进入归档根目录。**任何命令失败请立即停止**——`&&` 链会在解压前中止；不要继续后续安装步骤。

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

`SHA256SUMS.txt` 覆盖压缩包、`MANIFEST.txt` 与 `RELEASE_NOTES.md`；三个文件都会在验证前下载，且 `&&` 确保任意下载或校验失败后都不会解压（后续版本请更新版本标签与文件名）。归档根目录包含 `./nullarc-ctl`、`./install.sh`、`tools/nullarc_ctl/`（含 `transaction.py`）以及保留的 `v0.13.0` 载荷目录；`install/install.sh` 与 `install/uninstall.sh` 为保留的旧版文件。仓库中的可审计 [scripts/install.sh](scripts/install.sh) 是可选替代方案，用于下载、校验、解压并运行 `preflight` + `setup --dry-run`；使用前请先在仓库中审阅。

### 3. 先审阅 Dry-Run，再显式 Apply

在解压后的归档目录中，根目录 `./install.sh` 是 `./nullarc-ctl setup "$@"` 的薄封装；两者默认均为 **`--dry-run`**，只有显式传入 `--apply` 才会修改系统。请**二选一**——普通 setup 或带 EFI 的 setup（`--efi /Volumes/EFI`）——不要两条路径都运行。

**普通路径（本次不修补 EFI）。** 先预览计划：

```sh
sudo ./install.sh                        # 默认 --dry-run；等价于 sudo ./nullarc-ctl setup --dry-run
```

审阅计划中的变更与回滚/恢复命令。仅在批准计划后，再显式 apply：

```sh
sudo ./install.sh --apply                # 显式 apply；等价于 sudo ./nullarc-ctl setup --apply
```

**EFI 路径（互斥替代方案）。** 先将 OpenCore EFI 挂载到显式路径，预览 setup + EFI 合并计划：

```sh
sudo ./install.sh --efi /Volumes/EFI     # 默认 --dry-run 且包含 EFI 计划；等价于 sudo ./nullarc-ctl setup --efi /Volumes/EFI --dry-run
```

同时审阅系统与 EFI 计划。仅在批准两份计划后，再显式 apply：

```sh
sudo ./install.sh --efi /Volumes/EFI --apply   # 显式 apply；等价于 sudo ./nullarc-ctl setup --efi /Volumes/EFI --apply
```

- 直接向 `./install.sh` 传递 setup 选项（`--efi`、`--backup-dir`、`--apply`）；不要向封装脚本再传 `setup` 子命令。不要在同一个流程中再运行 `./nullarc-ctl setup` 或 `oc-patch`：封装脚本已调用 `setup`，而 `setup --efi` 已包含 `oc-patch` + 重封。避免重复应用。
- **CLI 与旧版脚本：** `./nullarc-ctl` 是完整 CLI（`preflight`、`setup`、`oc-patch`、`doctor`、`menu`、`rollback` 等）。归档中的 `install/install.sh`（`--windowserver`、`--check`）仅为兼容而逐字节保留自 `v0.13.0`，它不是事务化路径，不得用于新安装。从仓库检出运行时请使用 `tools/nullarc-ctl`（`tools/nullarc-ctl.sh` 为旧版兼容垫片）。
- **旧版本：** `v0.13.0` 归档未内置 CLI；请在仓库检出中运行 `sudo tools/nullarc-ctl setup --release-dir /path/to/nullarc-v0.13.0-macos26-x86_64 --dry-run`，审阅计划后仅在批准时以 `--apply` 运行同一命令，并遵守相同的前置条件与恢复警告。
- **事务化行为：** `setup --apply` 在首次实际变更前预检兼容性、完整性、签名、信任镜像、必需 bundle、完整 `kmutil` 参数（使用 `-A`/`--auxiliary-path`，绝不使用 `--aux-path`）以及可选 `--efi` / `--consolidate-daemons`；先在 staging 中生成、lint、签名并校验 `NMTrustList.kext`，并构建+检查候选 AuxKC 后再原子发布；备份与 manifest JSON/TSV 均 fail-closed fsync；既有同类型替换使用 `renamex_np(RENAME_SWAP)`，绝不原地覆盖或签名运行中的驱动，`nvrm610.conf` 保持 inode。首次实际变更前失败会干净中止；之后失败会触发经校验的自动逆序回滚。上次被中断的 setup 会在下一次 `--apply` 中先校验并回滚；dry-run 仅预览并在无法继续时 fail-closed 给出恢复命令。
- **回滚与恢复边界：** `setup` 会打印精确恢复命令与它创建的**实际备份目录**（默认 `/private/var/db/nullarc-ctl/setup-backups/setup-<timestamp>-<pid>/`，内含 `manifest.json`、`manifest.tsv`、已校验 `files/` 与暂存产物）。请使用该精确路径：

```sh
sudo ./nullarc-ctl rollback --backup-dir "<actual-backup-dir-printed-by-setup>" --apply
```

  若自动回滚失败，请保留备份目录、`manifest.json`、`rollback-failed.json` 与活动标记作为证据，并运行打印出的恢复命令（不要删除证据或开始新事务）。对于没有持久备份的旧版半安装，自动回滚不可行：请用 `./nullarc-ctl preflight` 与 `./nullarc-ctl doctor` 检查，从已知良好发布包、Time Machine 或可启动 EFI 备份恢复，或在审阅 `setup --dry-run` 后重新干净安装；只有 `--apply` 验证成功后才重启。

### 4. 重启与验证

在 `--apply` 验证成功后，请自行在合适时机手动重启，然后回到解压后的发布目录（`mktemp -d` 打印的路径下的 `nullarc-v0.14.0-macos26-x86_64`）运行检查：

```sh
./nullarc-ctl doctor          # HEALTHY：PASS=… WARN=0 FAIL=0
./nullarc-ctl menu            # 或交互式引导菜单
./nullarc-ctl ota-check       # 可选 OTA 就绪审计
```

### 5. 可选：单独修补 OpenCore EFI（`oc-patch`）

仅在**未**使用 `setup --efi` 时使用；否则请跳过（不要重复修补）。在解压后的发布目录先预览：

```sh
sudo ./nullarc-ctl preflight --efi /Volumes/EFI
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --dry-run
```

审阅差异与打印出的回滚命令。仅在审阅后，再显式 apply：

```sh
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --apply
```

`oc-patch` 会把 `NMTrust.kext` 紧排在 `Lilu.kext` 之后，启用 `PhxBringup.kext`（`MinKernel 25.0.0`）与 `SMCPhxSensor.kext`，禁用 `AMFIPass.kext`，把 `boot-args` 设为 `phx780m=1 phx_uma_vram=2`（严格 AMFI、无 `phxdebug=1`），设置 `csr-active-config = 03080000`（`0x803`），配置 `NVRAM → Delete`，并设置 `SecureBootModel = Disabled`——全部先输出 `--dry-run` 差异，带备份、`plutil -lint` / `ocvalidate` 校验与原子替换。手动速查表见 **[docs/INSTALL.md](docs/INSTALL.md)**。

> [!IMPORTANT]
> **必须遵守的安全红线**
> - **严格原子替换：** 绝不可原地覆盖或对正在运行的 `/System/.../NVMTLDriver.bundle` 执行 `codesign`（会直接导致 WindowServer `SIGBUS`）。务必在暂存区签名后通过 `./nullarc-ctl swap`（仓库检出使用 `tools/nullarc-ctl swap`；`renamex_np(RENAME_SWAP)`）原子切换。
> - **保留 `nvrm610.conf` 硬链 inode：** 修改 `nvrm610.conf` 必须原地写入（`O_WRONLY | O_TRUNC`），维持 `/Library/GPUBundles/nvmtl/` 与 `CoreTypes/.../PhxGPU/nvmtl/` 的同一硬链 inode。
> - **保持严格 AMFI 与 AuxKC 完整：** **不要**启用 `AMFIPass.kext` 或 `amfi=0x80` / `amfi_get_out_of_my_way=0x1`。每次重签驱动/dylib 后使用 `./nullarc-ctl trust-sync`（仓库检出使用 `tools/nullarc-ctl trust-sync`）更新 `NMTrustList.kext` 并重建 AuxKC（保留全部 5 个必需 kext，绝不把 `PhxBringup.kext` 放进 AuxKC）。
> - **锁定 `kKextBuild=36` 并重封 `boot-args`：** `PhxV2Tables.h` 必须保持 `kKextBuild=36`；修改任何 `boot-args` 后务必执行 `./nullarc-ctl reseal`（仓库检出使用 `tools/nullarc-ctl reseal`）或 `setup --efi` 同步更新 `startup-config.{m2,trial}.json` 的 `boot_args_sha256`。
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

# 可选：Stage 3 AIR -> NIR -> ACO 编译器 dylib（需外部 Mesa 构建树及 8 个预构建静态库；
# 构建配方不链接 LLVM，生产冷 AIR 解码仍使用 libLLVM）
MESA_DIR=/path/to/mesa MESA_BUILD=/path/to/mesa/build sh tools/stage3_air_nir_poc/build_dylib.sh
```

### 离线 CI 与回归测试

所有离线套件均为纯 CPU 确定性测试（零 GPU 派发、零宿主修改），并以 `nice -n 15` 降权运行：

```sh
# 统一离线 CI 套件目录（动态；--list 输出当前套件与分组）
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
nice -n 15 python3 -B tools/nullarc_offline_ci.py --list

# 常用专项测试
make test                 # 核心驱动、PMF、sysctl OID 容量与 surface 套件
make test-security        # NMTrust 策略、CSPRNG、safe_fopen、Wave32 与描述符守卫
make check-wave18b        # Wave 18B 多遍清屏、SceneKit 诊断与 FC 加固套件
make test-nullarc-ctl     # 统一运维 CLI 隔离沙箱单测
make test-item309-g2-stage3b  # 阶段 3B 运行时适配器（仅 CPU）

# 受限 AIR 前端集成测试（#269；手写测试夹具；无 Mesa 时仅元数据检查；
# 仅当 MESA_DIR/MESA_BUILD 指向外部 Mesa 构建树时编译前端）
nice -n 15 python3 -B tests/test_item312_air_frontend_integration.py

# 仓库与 diff 隐私 / PII 静态审计
python3 -B .github/scripts/privacy_audit.py
```

---

## 文档导航

| 分类 | 核心文档 |
|---|---|
| **安装与运维** | [安装指南](docs/INSTALL.md) · [安装指南（中文）](docs/INSTALL_ZH.md) · [可审计引导脚本（`scripts/install.sh`）](scripts/install.sh) · [统一 CLI（`nullarc-ctl`）](docs/NULLARC-CTL.md) · [OTA 与无缝升级](docs/SEAMLESS-UPGRADE-AND-OTA.md) · [v2 启动契约](docs/V2-STARTUP.md) · [发版流程](docs/RELEASE-PROCESS.md) |
| **硬件与兼容** | [硬件兼容列表（HCL）](docs/HCL.md) · [应用兼容矩阵](docs/APP-COMPAT-MATRIX.md) · [基准看板](docs/BENCHMARK-DASHBOARD.md) · [已知限制](KNOWN_ISSUES.md) · [问题记录](BUGS.md) |
| **原生 Metal（G2 与计算）** | [原生渲染 G2 3D 管线](docs/NATIVE-RENDER-G2-3D-PIPELINE.md) · [多遍 RTT 管线](docs/NATIVE-RENDER-MULTIPASS-PIPELINE.md) · [Wave 18B 集成报告](docs/wave18b-integration.md) · [原生计算后端](docs/NATIVE-COMPUTE-BACKEND.md) · [P0 零拷贝](docs/NATIVE-COMPUTE-ZEROCOPY.md) · [P3 CP-DMA Blit](docs/NATIVE-COMPUTE-P3-BLIT.md) · [G2 依赖阶段 1](docs/item302-native-g2-dependency-stage1.md) · [Stage 3A G2 契约](docs/item304-native-g2-backend-ops-stage3a.md) · [Stage 3B G2 适配器](docs/item309-g2-stage3b-runtime-adapter.md) |
| **Stage 3 AIR → NIR → ACO** | [Graphics ABI v2](docs/STAGE3-AIR-NIR-GRAPHICS-ABI-V2.md) · [图形 VS/PS 前端](docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md) · [Wave 18B FC 毕业评估](docs/wave18b-fc-readiness.md) · [Phase 5C 实机编译器](docs/STAGE3-AIR-NIR-PHASE5C.md) · [免 LLVM AIR 解码试点](docs/item303-llvm-free-air-decode.md) · [受限 AIR 前端测试（#269）](docs/item312-air-frontend-integration.md) |
| **内核、安全与功耗** | [免 `phxdebug=1` 内核自举](docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md) · [严格 AMFI 与 NMTrust](docs/ITEM48-SECURITY-AUDIT-AND-NMTRUST.md) · [PhxBringup 日志环与拒批计数](docs/ITEM268-PHXBRINGUP-LOGRING-AND-PT-REFUSAL.md) · [SMU 13.0.4 STAPM/STT 与 DYTC](docs/ITEM267-STAPM-CLIFF-AB-AND-PMF-FIX.md) · [SMCPhxSensor 传感器](docs/SMCPHX-SENSOR.md) |
| **显示、VCN 与 AI** | [DCN 3.1.4 零拷贝](docs/BUILD36-DCN-ZC.md) · [10-bit SDR 边界](docs/ITEM47-10BIT-HDR10-BOUNDARY.md) · [VCN 4.0.2 动态 GPUVM](docs/VCN-GPUVM-DYNAMIC-BO-DESIGN.md) · [按进程同步配置](docs/NVMTL-APP-PROFILES.md) · [Wave32 本地 AI](tools/ai/README.md) · [光追探针](tools/rtprobe/README.md) |
| **发行说明** | [v0.14.0（GitHub 发行说明）](https://github.com/AgnoyZ/nullarc/releases/tag/v0.14.0) · [v0.13.0](docs/RELEASE-v0.13.0.md) · [v0.12.0](docs/RELEASE-v0.12.0.md) · [v0.11.0](docs/RELEASE-v0.11.0.md) · [v0.10.0](docs/RELEASE-v0.10.0.md) · [v0.8.0](docs/RELEASE-v0.8.0.md) |

---

## 路线图与发布历史

详细里程碑见 [docs/roadmap.md](docs/roadmap.md)。

| 阶段 | 重点目标 | 状态 |
|---|---|---|
| **Native Metal 2M–2P** | 顶点颜色插值（2M）、独立构建（2N）、Apple AIR 渲染样例（2O）和系统 `metallib` 覆盖率统计（2P）。 | 开发中 |
| **Native Metal 3D–3G** | 设备与队列生命周期（3D）、资源所有权（3E）、统一命令规划（3F）、同步与提交（3G）。 | 开发中 |
| **Wave 19** | GFX11 tiled 4x MSAA 原生渲染与 Resolve（`SW_64KB_R_X/S_X/D_X`、`SQ_RSRC_IMG_2D_MSAA`）。 | 📋 规划中 |
| **功耗与韧性** | 默认安全的 GFXOFF / SDMA0 空闲驻留策略与 GPU 挂起隔离韧性加固。 | 📋 规划中 |
| **硬件泛化** | 推进更多 RDNA 3 / RDNA 3.5 型号实机点亮（`760M`、`740M`、`890M`、`RX 7000`）。 | 📋 规划中 |
| **暂缓范围** | 外接显示器（HDMI / USB-C DP 多屏）与 S0ix 系统睡眠/唤醒。 | ⏸️ 暂缓 |

<details>
<summary><b>版本演进时间线（<code>v0.4.0</code> → <code>v0.14.0</code> + <code>main</code>）</b></summary>

- **[`v0.14.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.14.0)（2026-12-26，标记 `7de0bfa`，PR #267）：** 基于保留 `v0.13.0` 载荷的自包含安装器发布——归档根目录新增 `./nullarc-ctl`、根目录 `./install.sh`（`setup "$@"` 薄封装，默认 `--dry-run`）、`tools/nullarc_ctl/*.py`（含 `transaction.py`）与 `tools/security/gen-cdhash-manifest.py`；统一事务化 `setup` 包含全阶段预检、staging 信任列表/AuxKC 校验、fsync 持久备份、自动逆序回滚与恢复命令；`install/` 旧脚本逐字节保留。68 条 manifest 记录（66 个普通文件 + 2 个符号链接）；56/56 项 `v0.13.0` 载荷记录逐字节一致；归档 SHA-256 `0c3578ad869c838ffc6f49b6e77824550783b955d7a770e2763cf6a1ba42c012`；仅离线验证（144 项测试，含 32 项事务测试，以及可复现性、隐私、安全解压）——不作实机验证声明，不声明新驱动特性。
- 此前的工作包括 G2 契约（#260、#262、#266）、缓冲区所有权（#264）、AIR 解析及前端（#263、#265、#269）和测试构建产物的原子发布（#268）。
- **`main` · Native Metal** — G2 绘制校验（3C）、严格 AIR 加载与缓存、计算和渲染管线测试、三角形 CPU 参考验证。独立路径默认关闭。 [#272](https://github.com/AgnoyZ/nullarc/pull/272) · [#276](https://github.com/AgnoyZ/nullarc/pull/276) · [#279](https://github.com/AgnoyZ/nullarc/pull/279) · [#280](https://github.com/AgnoyZ/nullarc/pull/280) · [#281](https://github.com/AgnoyZ/nullarc/pull/281) · [#282](https://github.com/AgnoyZ/nullarc/pull/282)
- **`v0.13.0` 之后（`main` Wave 18B，PR #233–#237，历史实机验收 `0bde7dfc`）：** Multipass G0 清屏前缀闭环、per-draw Set-0 纹理/采样器表、SceneKit 32 槽位稀疏缓冲重映射（`vbuf_slot_oob` 清零）、多类型 `fc_matrix` 实机位精确、**Wave 17 10 场景覆盖矩阵 10/10 全量原生零回退**；仅为历史硬件证据（未针对 `v0.14.0` 重跑）。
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
