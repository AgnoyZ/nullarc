> **默认分支 `main`（`AgnoyZ/nullarc:main`，`75869bb2`）：本项目当前所有已合并工作的主线，最新发布版本为 [`v0.13.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.13.0)（此前已发布 [`v0.12.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.12.0)、[`v0.11.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.11.0)、[`v0.10.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.10.0)、[`v0.9.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.9.0)、[`v0.8.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.8.0)、[`v0.7.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.7.0)、[`v0.6.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.6.0)、[`v0.5.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.5.0)、[`v0.4.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.4.0)）。**
> 分支拓扑：`main` 为默认开发主线；`upstream-main` 镜像上游 `luuumi-dev/nullarc:main`，`upstream34/vram-layout-fix` 仅作为历史过渡引用保留。已实机验收的预编译驱动包与 `SHA256SUMS.txt` 发布在 [GitHub Releases](https://github.com/AgnoyZ/nullarc/releases)；贡献约束、离线/实机验证边界与硬件安全门禁见 [AGENTS.md](AGENTS.md)。
> **`v0.13.0` 发行说明（待合并后发布）：[docs/RELEASE-v0.13.0.md](docs/RELEASE-v0.13.0.md)（Waves 15–18A：W15 同 CB 多遍 RTT 默认开启、真实应用 135/135 原生 G2、W16 13 桶回退遥测与 FC/GFX_TEX_EXT 可选管线、W17/17B 混合 Render+Blit CB 与 10 场景覆盖矩阵、W18A `point_sprite_coord`/`vfmt_matrix`/`fc_true` 精确修复与 `PhxBringup 2B1E2E5B` 12 KiB 日志环 + SMU13 STT 遥测，PR #205–#231，已 780M 实机验收）；`v0.12.0` 发行说明：[docs/RELEASE-v0.12.0.md](docs/RELEASE-v0.12.0.md)（Waves 10–14E：W14-NM2 60 帧原生渲染/窗口呈现、4 阶段 `VMIDB_SHARED` E2E、G2 20 场景 21 检查、SurfaceShare 退出闭环、原生 PMF 与 Stats.app 遥测，PR #182–#204）；`v0.11.0` 发行说明：[docs/RELEASE-v0.11.0.md](docs/RELEASE-v0.11.0.md)（Wave 9A W9-WS / W9-NATIVE / W9-GFXOFF，PR #178–#180）；`v0.10.0` 发行说明：[docs/RELEASE-v0.10.0.md](docs/RELEASE-v0.10.0.md)（Wave 8 + 8B + 8C，PR #171–#176）；`v0.8.0` 发行说明：[docs/RELEASE-v0.8.0.md](docs/RELEASE-v0.8.0.md)；Wave 6 Final r2（`0642e840`）780M 实机验收归档：[docs/WAVE6-FINAL-ACCEPTANCE-0642E840.md](docs/WAVE6-FINAL-ACCEPTANCE-0642E840.md)。**
>
> **近期版本与 `main` 核心里程碑（`v0.5.0` → `v0.7.0` → PR #75）：**
> - **免 `phxdebug=1` 全内核态自举、最小运行时 SIP 与传感器（`v0.5.0`，PR #23–#44）**：内核 boot-latched selector 128（`PHXN_SEL_BOOT_BRINGUP`）与 129（`PHXN_SEL_BOOT_FW_STAGE`）将 MES/KIQ 与 17 项 PSP 固件暂存全部迁入内核（`phx_boot_bringup`，`kKextBuild=36` 不变，[docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md](docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md)）；最小运行时 SIP `0x803`（保留 Debugging / DTrace / NVRAM / BaseSystem 保护）与严格 AMFI（`NMTrust.kext` + AuxKC `NMTrustList.kext`，无需 `AMFIPass` / `amfi=0x80`）；只读 AMD Zen 4 温度/功耗传感器 `SMCPhxSensor.kext`（7 个 AppleSMC key、零 `wrmsr`、[docs/SMCPHX-SENSOR.md](docs/SMCPHX-SENSOR.md)）；Metal 光追端到端实机通过（`VK_DESCRIPTOR_TYPE_MUTABLE_EXT`，512/512 hits @ 0.318 ms）、`app-profiles.conf` 按进程同步配置与 WindowServer 合成热点优化；VCN 4.0.2 128 MiB 高 UMA 相干 arena（支持 1080p AV1 8/10-bit 硬件解码）。
> - **原生计算后端 Stage 0–2D 与 SMU 13.0.4 功耗遥测（`v0.6.0`，PR #45–#53）**：`NVMTLDriver` 新增显式启用（`NVMTL_COMPUTE_BACKEND=native`）的 GFX11 PM4 原生计算路径，纯 C `PhxNativeABI` VMID B 传输、Wave32 硬互锁、深度 16 异步多 CB 管线、Set-0 描述符 ABI 与真实 Metal API 端到端实机验证（417/417 原生派发 100% 位精确、0 故障、[docs/NATIVE-COMPUTE-BACKEND.md](docs/NATIVE-COMPUTE-BACKEND.md)）；`PhxBringup` 新增 SMU 13.0.4 只读 STAPM 遥测（`StapmOpnLimit`/`StapmCurrentLimit`，实测 50 W 持续功耗平台、[docs/SMU13-POWER-LEVELING.md](docs/SMU13-POWER-LEVELING.md)）。
> - **原生计算 P0 零拷贝与 Stage 3 AIR → NIR → ACO 编译器（`v0.7.0`，PR #54–#63）**：原生计算 P0 `StorageModeShared` 持久化 VMID B 零拷贝 BO 与一致性状态机，16-CB 异步吞吐实机提升至 1.50–1.63×（Metal API 路径 `0.645 ms/batch` 对比 RADV `0.950–1.097 ms/batch`；直接原生基准 `0.407–0.464 ms/batch`，[docs/NATIVE-COMPUTE-ZEROCOPY.md](docs/NATIVE-COMPUTE-ZEROCOPY.md)）；独立版本化 C ABI 编译器 `libnullarc_air_nir.dylib`（仅导出 3 符号、仅链接 3 个系统库）通过 opt-in `dlopen` 接入原生 PM4 实机执行（[docs/STAGE3-AIR-NIR-PHASE5C.md](docs/STAGE3-AIR-NIR-PHASE5C.md)）。
> - **`v0.7.0` 之后已合入 `main` 的最新进展（PR #64–#75）**：
>   - **Stage 3 Phase 6 + 原生计算 P1 实机验收（PR #64–#66）**：MEC 4-dword 64-bit VA `PKT3_DISPATCH_INDIRECT`（移除非 MEC `SET_BASE`）与 2D `RSRC2` 修复，4/4 真实 Metal MSL 纯缓冲核（含 `matmul_128_f32`）在 780M 上 100% 位精确运行（`dispatches_air_nir=417`，`dispatches_native_indirect=1`，0 故障、[docs/STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md](docs/STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md)）。
>   - **Stage 3 Phase 7 覆盖率推进（PR #74）**：12,372 模块只读 AIR 缓存纯缓冲覆盖率提升至 **62.4% Release（`746/1,196`）/ 59.4% Debug（`710/1,196`）**，0 次 parse/G1 前端崩溃，并合入默认 fail-closed 的 opt-in 2D 纹理/原子前端（[docs/STAGE3-AIR-NIR-PHASE7.md](docs/STAGE3-AIR-NIR-PHASE7.md)）。
>   - **原生计算 P2（2D LINEAR 纹理 `T#`/`S#`）与 P3（MEC CP-DMA Blit 引擎）（PR #70–#71）**：GFX11 8-dword `T#` / 4-dword `S#` 与 RADV 两趟 Set-0 混合描述符布局（[docs/NATIVE-COMPUTE-P2-TEXTURES.md](docs/NATIVE-COMPUTE-P2-TEXTURES.md)），以及纯 C11 GFX11 MEC CP-DMA `nvmtl_pm4_gfx11_blit` 引擎（均已完成离线 ASan/UBSan 验证，实机验收待独立批准、[docs/NATIVE-COMPUTE-P3-BLIT.md](docs/NATIVE-COMPUTE-P3-BLIT.md)）。
>   - **原生渲染原型 G0 / G0B 与 WindowServer 审计（PR #68, #72, #73）**：完成 WindowServer 合成热点审计（[docs/WINDOWSERVER-NATIVE-RENDER-AUDIT.md](docs/WINDOWSERVER-NATIVE-RENDER-AUDIT.md)）、独立 GFX11 `IP_GFX` 离屏渲染 PM4 编码器（NGG-VS + PS + `SW_LINEAR` CB0 + PWS 冲刷）与带安全门禁的 `--live` 像素回读探针 `tools/native_render_g0_probe.c`（离线验证完成，实机运行待审批、[docs/NATIVE-RENDER-G0-PROTOTYPE.md](docs/NATIVE-RENDER-G0-PROTOTYPE.md)）。
>   - **VCN 4.0.2 动态 GPUVM BO 架构 Stage 1 & 2（PR #67, #69）**：突破 128 MiB 连续 arena 上限（面向 4K HEVC Main10 P010），实现内核 4 级可变页表、selector 130/131（默认 `debug.phx_vcn_gpuvm=0` fail-closed）与用户态 4K 规划器（离线验证完成，实机验收进行中、[docs/VCN-GPUVM-DYNAMIC-BO-DESIGN.md](docs/VCN-GPUVM-DYNAMIC-BO-DESIGN.md)）。
>   - **统一运维 CLI `tools/nullarc-ctl`（PR #75）**：纯 Python 3 标准库运维工具，提供 `doctor`、自动脱敏 `diag`、`ota-check`、`reseal`、`trust-sync`、基于 `renamex_np(RENAME_SWAP)` 的原子 `swap`/`rollback`、OCLP 风格 `install`/`unpatch`/`repatch` 以及单一 LaunchDaemon 整合 `daemon-consolidate`（[docs/NULLARC-CTL.md](docs/NULLARC-CTL.md)）。

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/brand/nullarc-logo-dark.svg">
    <img src="assets/brand/nullarc-logo-light.svg" alt="nullarc" width="420">
  </picture>
</p>

<p align="center">
  <b>Full RDNA 3 (AMD Radeon 780M / gfx1103) GPU Driver Stack for macOS Tahoe 26.</b><br>
  In-kernel v2 bring-up, DCN 3.1.4 120 Hz zero-copy display, Metal over RADV + Native GFX11 Compute &amp; AIR → NIR → ACO,<br>
  VCN 4.0.2 VideoToolbox hardware decode/encode, Zen 4 SMC sensors, and strict macOS AMFI / Library Validation.
</p>

<p align="center">
  <img alt="macOS Tahoe 26" src="https://img.shields.io/badge/macOS-Tahoe%2026.7.2-0B0D12?logo=apple&logoColor=white">
  <img alt="Radeon 780M gfx1103" src="https://img.shields.io/badge/GPU-Radeon%20780M%20%C2%B7%20gfx1103-FF3D2E?logo=amd&logoColor=white">
  <img alt="Metal + Native GFX11" src="https://img.shields.io/badge/Metal-RADV%20%2B%20Native%20GFX11-7C5CFF">
  <a href="https://github.com/AgnoyZ/nullarc/releases/tag/v0.13.0"><img alt="Release v0.13.0" src="https://img.shields.io/badge/release-v0.13.0-00B894"></a>
  <a href="LICENSE"><img alt="License" src="https://img.shields.io/badge/license-multi-FF2D87"></a>
</p>

<p align="center"><b>English / 中文</b> · <a href="README_RU.md">Русский (upstream)</a></p>

---

## Verified Live Hardware Baseline (`v0.7.0` + `main` @ `8a6dc89b`)

Live-verified on **ThinkBook 16 G6+ AHP** (AMD Ryzen 7 8845H, Radeon 780M / RDNA 3 `gfx1103`, 2560×1600 120 Hz eDP, macOS Tahoe 26.7.2 `25G332`) with strict macOS AMFI enabled and minimal runtime SIP (`0x803`):

| Area | Verified Status (`v0.7.0` + `main`) |
|---|---|
| **In-Kernel Boot & Security** | Zero-`phxdebug=1` in-kernel PSP firmware staging (selector 129) and MES/KIQ bring-up (selector 128) via `phx_boot_bringup` (`kKextBuild=36`); minimal runtime SIP `0x803` (keeps Debugging, DTrace, NVRAM, BaseSystem protections); strict AMFI / Library Validation via `NMTrust.kext` + AuxKC `NMTrustList.kext` (no `AMFIPass.kext` or `amfi=0x80`). |
| **DCN 3.1.4 120 Hz Display** | WindowServer composites on the 780M at 120 Hz with Layer-3 asynchronous zero-copy scan-out (`debug.phxfb_zerocopy=1`, `debug.phxfb_zc_async=1`) and HiDPI `NVMTL_PHX_SURFSHARE` zero-copy; dedicated BAR0 128 KiB VRAM double-buffered hardware cursor (`debug.phxfb_hwcursor=1`); opt-in dynamic 10-bit SDR (`ARGB2101010`, `debug.phxfb_10bit`); separated backlight state machine across display sleep/wake and mode rebinds; EDID 16" physical size & color-profile tooling. |
| **Power, Thermals & Sensors** | Sustained **50 W** platform boost tuning (`PhxBringup` SMU 13.0.4 STAPM/sPPT/fPPT read-only telemetry + `SSDT-DYTC-50W` shipped in release archives + `PhxCPPC` bounded boost ceiling); read-only `SMCPhxSensor.kext` publishing 7 AppleSMC keys (`TC0D/E/F/P`, `PCPC/PCPT/PSTR`, zero `wrmsr`); opt-in `debug.phx_gfxoff` (default `0`, 17/17 controlled real-silicon entries/wakes verified under SDMA0 unhalt). |
| **Metal, RT & AI Interlock** | Persistent verified `NVC1`/`ag1`/`vkpipe1` shader caches; Metal hardware ray tracing via `VK_DESCRIPTOR_TYPE_MUTABLE_EXT` (512/512 hits @ 0.318 ms, 0 errors); hard RDNA 3 Wave32 compute interlock (`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST` containing `cswave32`, scoped `NVMTL_ALLOW_NN`); per-process `app-profiles.conf` runtime sync profiles & WindowServer surface-keep grace optimization; Wave32 local AI wrapper (`tools/ai/`). |
| **Native Compute Backend (P0–P3)** | Opt-in (`NVMTL_COMPUTE_BACKEND=native`) pure-C `PhxNativeABI` VMID B transport & depth-16 async multi-CB pipeline (**live-verified**). **P0 zero-copy shared BO**: 1.50–1.63× speedup (Metal API 16-CB `0.645 ms/batch` vs RADV `0.950–1.097 ms/batch`; direct harness `0.407–0.464 ms/batch`, 0 staged copies). **P1 indirect dispatch**: live-accepted 4-dword GFX11 MEC 64-bit VA `PKT3_DISPATCH_INDIRECT` (4096/4096 bit-exact). **P2 & P3 (offline-verified)**: GFX11 `T#`/`S#` 2D LINEAR texture/sampler descriptors + RADV 2-pass Set-0 mixed layout (`nvmtl_pm4_gfx11_tex`) and standalone MEC CP-DMA blit engine (`nvmtl_pm4_gfx11_blit`). |
| **Stage 3 Native Compiler (AIR → NIR → ACO)** | Standalone opt-in `libnullarc_air_nir.dylib` (versioned C ABI v1: 3 exported symbols, 3 system libs only: `libc++`, `libSystem`, `libz`) loaded via `NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir`. **Live-verified** 4/4 real Metal MSL pure-buffer kernels (including 2D `matmul_128_f32`) 100% bit-exact on 780M (`dispatches_air_nir=417`, 0 faults). **Phase 7 offline scan**: **62.4% Release (`746/1,196`) / 59.4% Debug (`710/1,196`)** pure-buffer coverage across the 12,372-module AIR cache with 0 parse/G1 crashes, plus opt-in 2D texture/atomic frontend (fail-closed by default). |
| **Native Render Prototype (G0 / G0B)** | **Offline-verified** standalone GFX11 `IP_GFX` offscreen PM4 renderer (`nvmtl_pm4_gfx11_render`: NGG-VS, Wave32 PS, `SW_LINEAR` CB0, RB+ blend presets, PWS CB+GL2 flush, CP packet-walk validator) and gated `--live --i-understand-live-gpu` pixel-readback probe ([tools/native_render_g0_probe.c](tools/native_render_g0_probe.c)). Live 780M run awaits owner hardware approval. |
| **VCN 4.0.2 VideoToolbox** | **Live-verified** hardware decode (H.264, HEVC 8-bit & Main10 P010, AV1 8/10-bit 1080p) and hardware encode (H.264, HEVC 8-bit & Main10 P010) via `libphxvcnvt.dylib` + `NVMTLDriver.bundle` (`NVMTL_VCNVT=1` automatic zero-`dlopen` GUI injection, WindowServer excluded) on a 128 MiB high-UMA coherent arena (`debug.phx_vcn_arena_source=1`). VP9 decoder/registration exists (macOS x86_64 VT broker returns `-12906` by OS codec-set design). **Dynamic GPUVM BO (Stage 1 & 2, offline-verified)**: mutable 4-level VCN page table + selectors 130/131 (`debug.phx_vcn_gpuvm=0` default) + 4K planner targeting 4K HEVC Main10 P010 beyond 128 MiB; live bring-up in progress. |
| **Unified Operations CLI (`nullarc-ctl`)** | Pure Python 3 stdlib CLI ([tools/nullarc-ctl](tools/nullarc-ctl)): read-only `doctor`, privacy-scrubbed `diag`, `ota-check`; `--dry-run`-default `reseal`, `trust-sync` (AuxKC 5-kext guard), `renamex_np(RENAME_SWAP)` atomic `swap`/`rollback`, OCLP-style `install`/`unpatch`/`repatch`, and single-daemon `daemon-consolidate` ([docs/NULLARC-CTL.md](docs/NULLARC-CTL.md)). |

> [!NOTE]
> Offline tests (ASan/UBSan C/C++ suites and Python contract tests) never authorize a hardware acceptance claim. Capabilities marked **offline-verified** above are merged in `main` with full offline verification and remain gated or opt-in until owner-approved live 780M acceptance completes.

Active defect history and technical boundaries are also tracked in [KNOWN_ISSUES.md](KNOWN_ISSUES.md) and [BUGS.md](BUGS.md).

---

## Architecture

```mermaid
flowchart TD
  apps["Apps · WindowServer · VideoToolbox"] -->|Metal| plugin["NVMTLDriver.bundle<br/>Metal on RADV + Native GFX11 + auto VCNVT"]
  plugin -->|"Default: AIR → SPIR-V"| xlate["libnvmtl_translate.dylib"]
  plugin -->|"Opt-in: AIR → NIR → ACO"| airnir["libnullarc_air_nir.dylib<br/>Stage 3 Wave32 Compute Compiler"]
  plugin -->|Vulkan| radv["Mesa RADV<br/>libvulkan_radeon.dylib"]
  plugin -->|"Opt-in Native PM4 (VMID B)"| bringup["PhxBringup.kext (v2, kKextBuild=36)<br/>In-kernel PSP/MES · SMU13 · GPUVM · VCN 4.0.2"]
  airnir -.->|"GFX11 Wave32 ISA"| plugin
  apps -->|VideoToolbox| vcnvt["libphxvcnvt.dylib<br/>H.264 / HEVC / Main10 / AV1 / VP9"]
  plugin -->|IOAccelerator| accel["PhxAccel.kext<br/>NMXAccel · PhxAMDFB · PhxAGDC"]
  radv -->|"IOKit user client (VMID A)"| bringup
  vcnvt -->|"Coherent-MC / opt-in GPUVM BO"| bringup
  bringup --> gpu[("AMD Radeon 780M (gfx1103)")]
  accel -->|"Layer-3 async zero-copy + VRAM cursor"| panel["eDP Panel · DCN 3.1.4 (120 Hz)"]
  smc["SMCPhxSensor.kext<br/>Read-only SMN + RAPL (7 SMC keys)"] -.->|"VirtualSMC"| smchost["macOS Thermal / Power Telemetry"]
  nmtrust["NMTrust.kext + NMTrustList.kext"] -.->|"Strict AMFI CDHash + path allow-list"| plugin
  ops["tools/nullarc-ctl"] -.->|"doctor · diag · swap · trust-sync · OTA"| plugin
```

### Core Components

| Component | Install Path | Source | Role |
|---|---|---|---|
| `PhxBringup.kext` (v2) | OpenCore `EFI/OC/Kexts` | [`src/phxbringup/v2`](src/phxbringup/v2), [`src/phxbringup/core`](src/phxbringup/core) | In-kernel PSP firmware staging & MES/KIQ bring-up (selectors 128/129, zero `phxdebug=1`), SMU 13.0.4 PM & STAPM telemetry, per-process GPUVM, 4 GiB UMA VRAM pool, CSPRNG `SurfaceShare`, coherent-MC & opt-in dynamic GPUVM VCN 4.0.2 (`kKextBuild=36`). |
| `PhxAccel.kext` | AuxKC (`/Library/Extensions`) | [`src/phxaccel`](src/phxaccel) | `NMXAccel` IOAccelerator, `PhxAMDFB` Layer-3 async zero-copy display pipeline, BAR0 128 KiB VRAM hardware cursor, dynamic 10-bit SDR toggle, separated backlight state machine, EDID panel size, and `PhxAGDC`. |
| `SMCPhxSensor.kext` | OpenCore `EFI/OC/Kexts` | [`src/smcphx`](src/smcphx) | Read-only VirtualSMC plugin publishing 7 Zen 4 CPU temperature & package power keys (`TC0D/E/F/P`, `PCPC/PCPT/PSTR`) via SMN `0x00059800` and RAPL RDMSR (zero `wrmsr`). |
| `NMTrust.kext` + `NMTrustList.kext` | OpenCore `EFI/OC/Kexts` + AuxKC (`/Library/Extensions`) | [`src/nmtrust`](src/nmtrust) | Lilu plugin hooking `mac_file_check_library_validation` / `mac_file_check_mmap` to allow-list only verified driver CDHashes inside root-owned directories while keeping strict AMFI active system-wide. |
| `NVMTLDriver.bundle` | `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU` (symlinked at `/Library/GPUBundles`) | [`src/nmplugin`](src/nmplugin) | Metal-over-RADV plugin + opt-in Native GFX11 Compute backend (P0–P3), Native Render G0 encoder, mutable-descriptor RT, verified shader caches, Wave32 NN interlock, `app-profiles.conf`, and automatic GUI VCNVT registration (`NVMTL_VCNVT=1`). |
| `libnullarc_air_nir.dylib` | `PhxGPU/nvmtl` | [`tools/stage3_air_nir_poc`](tools/stage3_air_nir_poc), [`src/nmplugin/nvmtl_air_nir_abi.h`](src/nmplugin/nvmtl_air_nir_abi.h) | Standalone opt-in Stage 3 AIR → NIR → ACO GFX11 Wave32 compute compiler behind a 3-symbol, 3-system-lib versioned C ABI (`NVMTL_AIR_COMPILER=nir`). |
| `libphxvcnvt.dylib` | `PhxGPU/nvmtl` (embedded in `NVMTLDriver.bundle`) | [`src/vcn`](src/vcn), [`src/nmplugin`](src/nmplugin) | VCN 4.0.2 VideoToolbox hardware decoder (H.264 / HEVC / Main10 / AV1 / VP9) and hardware encoder (H.264 / HEVC / Main10 P010), plus Stage 2 dynamic GPUVM BO transport. |
| `libvulkan_radeon.dylib` | `PhxGPU/nvmtl` | Mesa + [`mesa-patches-phoenix`](mesa-patches-phoenix) | Mesa RADV for `gfx1103` with Darwin winsys. |
| Operations & Boot Tooling | `/Library/LaunchDaemons`, `/Library/Application Support/Nullarc` | [`tools/nullarc-ctl`](tools/nullarc-ctl), [`tools/nullarc_ctl`](tools/nullarc_ctl), [`tools/installer`](tools/installer) | Unified `nullarc-ctl` CLI (`doctor`, `diag`, `ota-check`, `reseal`, `trust-sync`, atomic `swap`/`rollback`, `install`/`unpatch`/`repatch`, `daemon-consolidate`) and sealed `boot_args_sha256` v2 startup orchestration. |

`libnvmtl_translate.dylib` (Metal AIR → SPIR-V, LGPL-3.0, based on `metal2vulkan`) ships prebuilt with NullMoth's plugin. The `NVMTL` prefix comes from NullMoth as well: none of this is an NVIDIA driver.

---

## Key Documentation Index

| Topic | Document |
|---|---|
| **Installation & Recovery** | [docs/INSTALL.md](docs/INSTALL.md) · [docs/SEAMLESS-UPGRADE-AND-OTA.md](docs/SEAMLESS-UPGRADE-AND-OTA.md) · [docs/V2-STARTUP.md](docs/V2-STARTUP.md) |
| **Unified Operations CLI** | [docs/NULLARC-CTL.md](docs/NULLARC-CTL.md) · [tools/installer/README.md](tools/installer/README.md) |
| **In-Kernel Boot, SIP & Strict AMFI** | [docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md](docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md) · [docs/SIP-MINIMAL-AND-GFXOFF-SOAK.md](docs/SIP-MINIMAL-AND-GFXOFF-SOAK.md) · [docs/ITEM48-SECURITY-AUDIT-AND-NMTRUST.md](docs/ITEM48-SECURITY-AUDIT-AND-NMTRUST.md) |
| **Native Compute Backend (Stage 0–2D, P0–P3)** | [docs/NATIVE-COMPUTE-BACKEND.md](docs/NATIVE-COMPUTE-BACKEND.md) · [docs/NATIVE-COMPUTE-ZEROCOPY.md](docs/NATIVE-COMPUTE-ZEROCOPY.md) · [docs/NATIVE-COMPUTE-P1-INDIRECT.md](docs/NATIVE-COMPUTE-P1-INDIRECT.md) · [docs/NATIVE-COMPUTE-P2-TEXTURES.md](docs/NATIVE-COMPUTE-P2-TEXTURES.md) · [docs/NATIVE-COMPUTE-P3-BLIT.md](docs/NATIVE-COMPUTE-P3-BLIT.md) |
| **Stage 3 AIR → NIR → ACO Compiler** | [docs/STAGE3-AIR-NIR-PHASE5.md](docs/STAGE3-AIR-NIR-PHASE5.md) · [docs/STAGE3-AIR-NIR-PHASE5C.md](docs/STAGE3-AIR-NIR-PHASE5C.md) · [docs/STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md](docs/STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md) · [docs/STAGE3-AIR-NIR-PHASE7.md](docs/STAGE3-AIR-NIR-PHASE7.md) |
| **Native Render & WindowServer Audits** | [docs/WINDOWSERVER-OPT-AUDIT.md](docs/WINDOWSERVER-OPT-AUDIT.md) · [docs/WINDOWSERVER-NATIVE-RENDER-AUDIT.md](docs/WINDOWSERVER-NATIVE-RENDER-AUDIT.md) · [docs/NATIVE-RENDER-G0-PROTOTYPE.md](docs/NATIVE-RENDER-G0-PROTOTYPE.md) |
| **VCN 4.0.2 VideoToolbox & Dynamic GPUVM** | [docs/VCN-402-AV1-VP9-ENC-ENHANCEMENTS.md](docs/VCN-402-AV1-VP9-ENC-ENHANCEMENTS.md) · [docs/VCN-AV1-VP9-AND-BENCH-REPORT.md](docs/VCN-AV1-VP9-AND-BENCH-REPORT.md) · [docs/VCN-GPUVM-DYNAMIC-BO-DESIGN.md](docs/VCN-GPUVM-DYNAMIC-BO-DESIGN.md) |
| **Display, Power, Sensors & Metal Sync** | [docs/BUILD36-DCN-ZC.md](docs/BUILD36-DCN-ZC.md) · [docs/DISPLAY-SIZE-COLOR-REFRESH-AUDIT.md](docs/DISPLAY-SIZE-COLOR-REFRESH-AUDIT.md) · [docs/ITEM47-10BIT-HDR10-BOUNDARY.md](docs/ITEM47-10BIT-HDR10-BOUNDARY.md) · [docs/SMCPHX-SENSOR.md](docs/SMCPHX-SENSOR.md) · [docs/SMU13-POWER-LEVELING.md](docs/SMU13-POWER-LEVELING.md) · [docs/NVMTL-APP-PROFILES.md](docs/NVMTL-APP-PROFILES.md) · [docs/ITEM70-RT-VA-AI-MATRIX.md](docs/ITEM70-RT-VA-AI-MATRIX.md) |
| **Contributor Baseline & Issues** | [AGENTS.md](AGENTS.md) · [KNOWN_ISSUES.md](KNOWN_ISSUES.md) · [BUGS.md](BUGS.md) · [docs/roadmap.md](docs/roadmap.md) |

---

## Installing & Operating

Download `nullarc-v0.13.0-macos26-x86_64.tar.gz` and `SHA256SUMS.txt` from the **[AgnoyZ/nullarc Releases page](https://github.com/AgnoyZ/nullarc/releases)**, verify with `shasum -a 256 -c SHA256SUMS.txt`, and follow **[docs/INSTALL.md](docs/INSTALL.md)** and **[docs/NULLARC-CTL.md](docs/NULLARC-CTL.md)**.

```sh
# Health check, OTA readiness, and privacy-scrubbed diagnostic report
tools/nullarc-ctl doctor
tools/nullarc-ctl ota-check
tools/nullarc-ctl diag --out /tmp/nullarc-diag.md

# Preview (--dry-run default) and apply verified release install / post-OTA repatch
sudo tools/nullarc-ctl install --release-tarball /path/to/nullarc-v0.7.0-macos26-x86_64.tar.gz --dry-run
sudo tools/nullarc-ctl repatch --release-dir /path/to/nullarc-release --dry-run
```

> [!IMPORTANT]
> - With `NMTrust.kext` + AuxKC `NMTrustList.kext`, **do not** enable `AMFIPass.kext` or `amfi=0x80` / `amfi_get_out_of_my_way=0x1`: strict macOS AMFI and Library Validation stay enabled.
> - `kKextBuild` in `src/phxbringup/v2/PhxV2Tables.h` must remain `36`. Never overwrite or `codesign` a live `NVMTLDriver.bundle` in place (causes WindowServer `SIGBUS`); use `tools/nullarc-ctl swap` (`renamex_np(RENAME_SWAP)`) and `tools/nullarc-ctl trust-sync` (preserving all existing AuxKC kexts). Always write `nvrm610.conf` in place to preserve its hardlink inode.
> - On `v0.5.0+` in-kernel boot hosts (`in_kernel_boot: true` with `phx_boot_bringup`), `phxdebug=1` is no longer required; legacy `mesboot` setups still require `phxdebug=1`. Any `boot-args` edit must be resealed with `tools/nullarc-ctl reseal` so `boot_args_sha256` stays synchronized across `startup-config.{m2,trial}.json`.
> - Preserve the RDNA 3 Wave32 compute interlock (`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST` containing `cswave32`, and exact bounded process names in `NVMTL_ALLOW_NN`).

---

## Building & Offline Testing

On macOS (Xcode Command Line Tools + [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK)):

```sh
sh src/phxbringup/v2/build.sh /path/to/MacKernelSDK   # PhxBringup.kext (v2, kKextBuild=36)
sh src/phxaccel/build.sh /path/to/MacKernelSDK        # PhxAccel.kext
sh src/nmtrust/build.sh /path/to/MacKernelSDK         # NMTrust.kext (Lilu plugin)
sh src/smcphx/build.sh /path/to/MacKernelSDK          # SMCPhxSensor.kext (VirtualSMC plugin)
sh src/nmplugin/build.sh                              # NVMTLDriver.bundle
sh src/nmplugin/build-phxvcnvt.sh                     # libphxvcnvt.dylib

# Optional Stage 3 AIR -> NIR -> ACO compiler dylib (requires external Mesa build tree)
MESA_DIR=/path/to/mesa MESA_BUILD=/path/to/mesa/build sh tools/stage3_air_nir_poc/build_dylib.sh
```

Unit and offline regression suites run without touching the live system or dispatching GPU work:

```sh
make test                         # Core, security, native compute, render G0, Stage 3, VCN, ops
make test-security                # NMTrust, CSPRNG, safe_fopen, Wave32 & descriptor guards
make test-native-compute-backend  # Native Compute P0–P2 ASan/UBSan suite
make test-native-blit             # Native Compute P3 CP-DMA blit ASan/UBSan suite
make test-native-render-g0        # Native Render G0/G0B ASan/UBSan & dry-run probe
make test-nullarc-ctl             # Unified nullarc-ctl CLI isolated fake-root tests
```

See [tools/ai/README.md](tools/ai/README.md) for Wave32-interlocked local AI inference on RADV Vulkan and [tools/rtprobe/README.md](tools/rtprobe/README.md) for Vulkan/Metal hardware ray-tracing probes.

---

## Roadmap

### Shipped (`v0.4.0` → `v0.7.0` + `main` through PR #75)
- Full 780M macOS Tahoe desktop with 120 Hz DCN 3.1.4 Layer-3 async zero-copy, BAR0 VRAM hardware cursor, 10-bit SDR toggle, and backlight state recovery.
- Zero-`phxdebug=1` in-kernel PSP/MES boot (`kKextBuild=36`), minimal SIP `0x803`, strict AMFI (`NMTrust` + `NMTrustList`), and read-only `SMCPhxSensor.kext`.
- Metal over RADV with hardware ray tracing (`VK_DESCRIPTOR_TYPE_MUTABLE_EXT`), Wave32 compute interlock, `app-profiles.conf`, and WindowServer surface-keep optimization.
- VCN 4.0.2 VideoToolbox hardware decode/encode (H.264 / HEVC / Main10 / 1080p AV1) on a 128 MiB high-UMA arena, plus offline-verified Stage 1/2 dynamic GPUVM BO architecture.
- Native Compute Backend (Stage 0–2D + live-verified P0 zero-copy & P1 MEC indirect; offline-verified P2 2D textures & P3 CP-DMA blit), Stage 3 AIR → NIR → ACO compiler (4/4 live Metal pure-buffer kernels; Phase 7 62.4% release corpus coverage), Native Render G0/G0B offline prototype, and unified `tools/nullarc-ctl` operations CLI.

### Active / In Progress
- **VCN 4K Dynamic GPUVM BO Live Stabilization**: live 780M validation of `debug.phx_vcn_gpuvm=1` for 4K HEVC Main10 P010 streams beyond the 128 MiB contiguous arena limit.
- **Native Compute P3B Blit Wiring**: wiring the P3 MEC CP-DMA blit engine (`nvmtl_pm4_gfx11_blit`) into `NVMTLObjects.m` mixed blit+compute command buffers and live validation of P2 2D LINEAR textures.
- **Native Render G0B Live Acceptance → G0.5 Textured Quad → G1 WindowServer Fast Path**: owner-approved live G0B `IP_GFX` smoke, followed by `T#`/`S#` textured quad rendering (G0.5) and conditional simple-2D WindowServer compositing (G1).
- **Stage 3 Phase 8 AIR → NIR → ACO**: pushing pure-buffer corpus coverage to 75%+ and expanding 2D texture/sampler compute corpus validation.
- **Power, Resilience & Hardware Generalization**: default-safe GFXOFF / SDMA0 idle residency policy, per-context GPU hang isolation and recovery resilience, and RDNA 3 / RDNA 3.5 hardware generalization (`760M` / `740M` / `890M` / `RX 7000`).

### Known Limitations & Planned (Deferred)
- **S0ix / S3 System Sleep-Wake**: Phoenix laptops disable legacy S3 (`XS3`) in favor of S0ix; full sleep/hibernation resume with zero-copy display remains deferred.
- **External Displays (HDMI / USB-C DP)**: DCN 3.1.4 / DMUB multi-head hotplug bring-up awaits external display hardware validation.
- **FairPlay DRM & Platform VT Boundaries**: hardware FairPlay DRM is unavailable on Hackintosh SMBIOS configurations; macOS x86_64 VideoToolbox's broker rejects `vp09` (`-12906`) before consulting registered factories.

---

## The Name

**null + arc**: the empty-set sign of a driver that did not exist, its ring opened into an arc.
See the [brand guide](assets/brand/README.md).

## License and Credits

Several licenses apply; see [LICENSE](LICENSE), [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and [LICENSES/](LICENSES).

- Code written for nullarc (`src/phxbringup`, `src/nmtrust`, `src/smcphx`, `src/vcn`, `tools/phxctl`, `tools/installer`, `tools/nullarc_ctl`, `tools/stage3_air_nir_poc`, …): MIT, or GPL-2.0-only at your option.
- `src/phxaccel`, `src/nmplugin`, `tools/nvmtl-patches`: derived from NullMoth's macOS driver, **PolyForm Noncommercial 1.0.0** — no commercial use.
- `mesa-patches-phoenix`: MIT, as Mesa. Release packages also carry LGPL-3.0 (shader translator), LLVM and AMD firmware; see the notices.

Forked from and built on the work of **[luuumi-dev/nullarc](https://github.com/luuumi-dev/nullarc)**, the Linux `amdgpu` team, Mesa, NullMoth, [Cobalt64](https://cobalt64.com), [Acidanthera](https://github.com/acidanthera), and the AMD-OSX community.
