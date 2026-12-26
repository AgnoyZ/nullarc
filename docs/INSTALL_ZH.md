# 安装 NullArc（`v0.13.0+`）—— 5 分钟快速开始

[English](INSTALL.md) · **简体中文** · [Русский (upstream Build 34 reference)](INSTALL_RU.md)

本文档是面向 **NullArc `v0.13.0+`** 的当前安装指南：

- **严格 macOS AMFI**：通过 `NMTrust.kext` + AuxKC `NMTrustList.kext` 实现（无需 `AMFIPass.kext` 与 `amfi=0x80`）。
- **最小运行时 SIP `0x803`**（`csr-active-config = 03080000`）。
- **免 `phxdebug=1` 全内核态 M2 自举**（`PhxBringup.kext` v2，`kKextBuild=36`）。
- **单一 CLI 入口：** `nullarc-ctl`（`preflight` · `setup` · `oc-patch` · `doctor` · `menu`）。

所有变更命令严格默认 **`--dry-run`**（零磁盘写入）。先审阅计划，再显式传入 **`--apply`**。

---

## 0. 安全检查清单（30 秒）

在修改启动 kext 或 AuxKC 之前，请确保已准备恢复路径：

- [ ] **可启动 USB 备份 EFI 文件夹**（以及 `/Library/Extensions` 与 `/Library/KernelCollections/AuxiliaryKernelExtensions.kc` 的时间戳备份）。
- [ ] **受支持的 GPU**（RDNA 3 / `gfx1103`，PCI ID 之一）：

  | GPU | PCI ID | 说明 |
  |---|---|---|
  | Radeon 780M（Hawk Point / Phoenix） | `1002:1900`、`1002:15bf` | Tier 1 实机验证 / 架构匹配 |
  | Radeon 890M / Strix Point | `1002:150e` | Tier 1 架构匹配 |
  | Radeon 860M / Krackan Point | `1002:1586` | Tier 1 架构匹配 |

  固件版本与点亮边界见 **[硬件兼容列表](HCL.md)**。
- [ ] **macOS Tahoe 26.x**（`x86_64`），通过 OpenCore 引导且基础配置可用（`Lilu.kext`、`VirtualSMC.kext`）。
- [ ] 需要自动执行 `oc-patch` 时，**已挂载 OpenCore EFI 分区**（通常为 `/Volumes/EFI`）。

> [!IMPORTANT]
> NullArc 不会自动应用任何变更。请先带 `--dry-run` 运行下列每条命令并阅读计划。

---

## 1. 下载并校验发布包

前往 **[Releases](https://github.com/AgnoyZ/nullarc/releases/latest)** 下载最新发布包与 `SHA256SUMS.txt`，校验完整性并解压：

```sh
mkdir -p ~/nullarc && cd ~/nullarc
curl -fLO https://github.com/AgnoyZ/nullarc/releases/latest/download/nullarc-v0.13.0-macos26-x86_64.tar.gz
curl -fLO https://github.com/AgnoyZ/nullarc/releases/latest/download/SHA256SUMS.txt
shasum -a 256 -c SHA256SUMS.txt
tar -xzf nullarc-v0.13.0-macos26-x86_64.tar.gz
cd nullarc-v0.13.0-macos26-x86_64
```

希望先审阅脚本再运行？可使用可审计引导脚本 **[`scripts/install.sh`](../scripts/install.sh)** —— 它会下载最新发布包、严格通过 `shasum -a 256 -c` 校验 `SHA256SUMS.txt`、解压，并且只启动只读的 `preflight` / `setup --dry-run`（绝不自动执行 `sudo --apply`）：

```sh
curl -fsSL https://raw.githubusercontent.com/AgnoyZ/nullarc/main/scripts/install.sh -o nullarc-install.sh
less nullarc-install.sh          # 运行前先审阅
bash nullarc-install.sh          # 下载 + 校验 + 解压 + dry-run setup
bash nullarc-install.sh --menu   # 或启动交互式菜单
```

---

## 2. 运行引导式安装（先 Dry-Run，再 Apply）

### 自包含发布包（`v0.14.0+` 归档）

当前打包器生成的发布包会在归档根目录自带 `./nullarc-ctl`、`./install.sh`、`tools/nullarc_ctl/` 与 `tools/security/gen-cdhash-manifest.py`，**无需克隆仓库**：

```sh
sudo ./nullarc-ctl setup --dry-run
sudo ./nullarc-ctl setup --apply
```

- `./install.sh` 是 `./nullarc-ctl setup "$@"` 的薄封装（同样默认 `--dry-run`）。
- **唯一文档化安装入口：** `nullarc-ctl setup` 是安装/升级的唯一入口；CLI 与交互式菜单项 **Guided Install / Upgrade (setup)** 调用同一套事务化 `run_setup` 实现。
- 偏好菜单？运行 `./nullarc-ctl menu`（或 `./nullarc-ctl tui`）。每个变更类菜单项都会先显示 `--dry-run` 计划，并要求输入完整单词 `APPLY` 才会执行。
- **事务化保证：** `setup --apply` 在首次变更前预检所有阶段（含可选 `--efi` 与 `--consolidate-daemons`），校验完整 `kmutil` 参数符合文档语法（使用 `-A`/`--auxiliary-path`，绝不使用 `--aux-path`）并探测工具能力。首次安装时先在 staging 中生成、lint、签名并校验 `NMTrustList.kext`，再完成必需 kext 与签名检查；候选 `AuxiliaryKernelExtensions.kc` 在 staging 中使用最终 bundle 路径构建并检查后，才原子发布。已有的同类型文件/目录替换（驱动 bundle、nvmtl dylibs、信任列表、AuxKC、配置、EFI kext）在支持时使用 `renamex_np(RENAME_SWAP)` 原子交换；新建/类型变化的路径使用同目录暂存重命名，符号链接使用原子替换，绝不原地覆盖或签名运行中的驱动，`nvrm610.conf` 通过原地写入保留 inode。
- **持久备份与自动回滚：** 首次变更前创建已校验的备份目录（默认位于 `/private/var/db/nullarc-ctl/setup-backups/`，每个事务唯一；使用 `--backup-dir DIR` 时，显式提供的既有空目录会保留原有权限模式并被复用，非空路径会使用唯一同名后缀且绝不覆盖），包含 `manifest.json`、`manifest.tsv`、校验过的 `files/` 副本、原始 inode 与 absent 记录、符号链接、元数据、配置文件、信任列表、AuxKC、缓存及可选 daemon/EFI 文件。备份文件与 manifest JSON/TSV 均执行 fail-closed fsync：任何 open/fsync 失败（含 `EIO`/`ENOSPC`）都会在实际变更前中止。普通文件 fsync 从不忽略错误；仅对目录描述符中平台/文件系统明确不支持的 `EINVAL`/`ENOTSUP`/`EOPNOTSUPP` 结果做窄范围容忍并在此记录，其他目录同步错误同样 fail closed。首次实际变更前的失败会中止并仅清理事务创建的路径（保留既有父目录、显式空备份目录与先前证据）；实际变更后的失败在可行时自动逆序回滚、恢复并校验已快照条目，同时打印带真实备份路径的恢复命令。若回滚或标记清理无法完成，会保留备份、manifest、证据与活动标记供恢复；恢复前请勿删除证据。
- **中断恢复：** 若上次 `setup --apply` 被中断，下一次 `setup --apply` 会先校验并回滚上次事务再开始（遗留的 committed/rolled-back 标记会被安全清理；标记清理失败时保留证据并 fail closed）；`setup --dry-run` 严格只读并 fail-closed 给出恢复命令。并发 setup 会被拒绝。
- **恢复边界（旧版失败且无备份的安装）：** 旧版安装器产生的已失败状态（例如 `--aux-path` 导致驱动/信任列表已改但 AuxKC 未重建，或旧驱动被删除且无备份）没有持久 manifest 与原始副本，**无法**自动回滚。不要盲目重试 setup，也不要指望重启可修复半应用状态。请先用 `preflight`/`doctor` 检查，从已知良好发布包、Time Machine 或可启动 EFI 备份恢复，或从已校验发布包重新执行 `setup --dry-run` 后再 `setup --apply`。重启不是恢复手段；仅在 `setup --apply` 验证成功后再重启。
- 若要在同一次流程中修补 OpenCore，请加 `--efi /Volumes/EFI`：
  ```sh
  sudo ./nullarc-ctl setup --efi /Volumes/EFI --dry-run
  sudo ./nullarc-ctl setup --efi /Volumes/EFI --apply
  ```
  `setup` 会自动把 `startup-config.{m2,trial}.json` 中的 `boot_args_sha256` 重新密封为修补后的 EFI `boot-args`，避免触发 `hidpi-contract-digest-mismatch`。

### 当前 `v0.13.0` 归档（从仓库检出运行）

已发布的 `v0.13.0` 归档尚未内置 CLI。在下一个自带 `./nullarc-ctl` 的发布包发布前，请从仓库检出运行同一套 CLI：

```sh
git clone https://github.com/AgnoyZ/nullarc.git
cd nullarc
sudo tools/nullarc-ctl setup --release-dir /path/to/nullarc-v0.13.0-macos26-x86_64 --dry-run
sudo tools/nullarc-ctl setup --release-dir /path/to/nullarc-v0.13.0-macos26-x86_64 --apply
# 可选交互式菜单：
tools/nullarc-ctl menu --release-dir /path/to/nullarc-v0.13.0-macos26-x86_64
```

`setup` 依次执行：

1. 所有阶段的只读 `preflight`（兼容性、SIP、AMFI、磁盘空间、EFI 就绪度、可选 daemon/EFI 前置条件、必需 kext bundle、签名、信任列表/AuxKC 计划及 `kmutil` 能力/参数校验）；
2. 发布包完整性（`MANIFEST.txt` SHA-256 + `codesign --verify --deep --strict`）；
3. 在首次实际变更前写入持久备份快照与已校验且 fsync 的 manifest（备份目录通常按事务唯一，显式空 `--backup-dir` 除外；I/O 同步失败 fail closed；窄范围目录同步不支持例外见上）；
4. 系统侧安装（`PhxGPU` 原子交换、首次安装先 staging/校验 `NMTrustList.kext` 再执行 bundle 守卫、在 staging 中以最终 bundle 路径构建并检查候选 AuxKC、原子发布、保留第三方 kext 的 5-kext 守卫）；
5. 可选的 `--consolidate-daemons`；
6. 可选的 `--efi` OpenCore 修补 + `boot_args_sha256` 重封；
7. 最终校验；首次实际变更前的失败会中止并清理事务创建路径，之后失败在可行时自动逆序回滚（无法完成时保留证据并给出真实恢复命令）。

---

## 3. 修补 OpenCore EFI（自动或手动速查表）

### 自动方式（`oc-patch`）

挂载 EFI 分区（例如 `sudo diskutil mount disk0s1`），先预览再应用：

```sh
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --dry-run
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --apply
```

`oc-patch` 会：

- 复制发布包中暂存的 `EFI/OC/Kexts/*.kext`（`PhxBringup.kext`、`NMTrust.kext`、`SMCPhxSensor.kext`，以及可选的 `PhxCPPC.kext`），替换前为原 kext 生成时间戳备份；
- 若缺少 `Lilu.kext` 则 fail-closed 拒绝；把 `NMTrust.kext` 紧排在 `Lilu.kext` **之后**；
- 启用 `PhxBringup.kext`（`MinKernel 25.0.0`）与暂存的传感器/CPPC kext；禁用 `AMFIPass.kext`（绝不删除无关的用户 kext）；
- 从 `boot-args` 中移除 `amfi=0x80`、`amfi_get_out_of_my_way=0x1`、`-amfipassbeta` 与历史遗留的 `phxdebug=1`，同时保留你的其他参数（例如 `alcid=11`、`-btleadv`），并确保存在 `phx780m=1 phx_uma_vram=2`；
- 把 `csr-active-config` 设为 `03080000`（`0x803`），并在 `NVRAM → Delete` 中同时列出 `boot-args` 与 `csr-active-config`；
- 设置 `Misc → Security → SecureBootModel = Disabled`；
- 备份 `config.plist`，使用 `plutil -lint`（以及可用的 `ocvalidate`）校验，随后原子替换 `config.plist` 并打印精确回滚命令。

### 手动速查表（手改 `config.plist`）

| 位置 | 必需设置 |
|---|---|
| `EFI/OC/Kexts/` | 复制 `PhxBringup.kext`、`NMTrust.kext`、`SMCPhxSensor.kext`（可选 `PhxCPPC.kext`）。 |
| `Kernel → Add` | 启用 `Lilu.kext`；把 **`NMTrust.kext` 紧排在 `Lilu.kext` 之后**；启用 `PhxBringup.kext` 并设 `MinKernel` `25.0.0`；启用 `SMCPhxSensor.kext`；**禁用** `AMFIPass.kext`。 |
| `NVRAM → Add → 7C436110-AB2A-4BBB-A880-FE41995C9F82 → boot-args` | `phx780m=1 phx_uma_vram=2` 加上你的平台参数（`alcid=...`、`-btleadv` 等）。**不要**包含 `amfi=0x80`、`amfi_get_out_of_my_way=0x1`、`-amfipassbeta` 或 `phxdebug=1`。 |
| `NVRAM → Add → 7C436110-AB2A-4BBB-A880-FE41995C9F82 → csr-active-config` | `03080000`（`0x803`，最小运行时 SIP）。 |
| `NVRAM → Delete → 7C436110-AB2A-4BBB-A880-FE41995C9F82` | 同时列出 `boot-args` 与 `csr-active-config`。 |
| `Misc → Security → SecureBootModel` | `Disabled`。 |

使用 `ocvalidate` 校验（必须 0 问题）。严格 AMFI **不需要** `AMFIPass.kext` 或 `amfi=0x80`。

---

## 4. 重启并验证（一条命令）

重启后运行一条命令完成健康检查：

```sh
sudo reboot
# 重启后，在解压的发布包目录中运行：
./nullarc-ctl doctor
```

健康的输出类似：

```text
nullarc-ctl doctor  (macOS 26.7.2 25G332 / Darwin 25.6.0)
------------------------------------------------------------------------------
[PASS]  phxbringup         build=36 boot-state=2 startup=31 vcn-fw=Yes
[PASS]  kexts              PhxBringup=2B1E2E5B PhxAccel=FCEA4C07 ...
[PASS]  nmtrust_list       9/9 exact unique CDHashes match live PhxGPU binaries
[PASS]  auxkc              5 kexts present (all 5 required kexts verified)
[PASS]  boot_args_seal     boot_args_sha256=... sealed across 2 config(s)
[PASS]  fault_sysctls      all 7 fault sysctls == 0
------------------------------------------------------------------------------
Summary: HEALTHY  (PASS=12 WARN=0 FAIL=0, WindowServer PID=...)
```

其他实用只读检查：

```sh
./nullarc-ctl preflight --efi /Volumes/EFI
./nullarc-ctl ota-check
./nullarc-ctl diag --out /tmp/nullarc-diag.md
```

---

<details>
<summary><b>高级 / 恢复</b></summary>

### 紧急开关（无需重启、无需修改 kext）

在 `/Users/Shared/gpu/` 下创建文件，即可在下一次运行时守护进程动作前禁用对应子系统：

| 紧急开关 | 作用 |
|---|---|
| `/Users/Shared/gpu/phx-off` | 紧急禁用全部 GPU 自举 |
| `/Users/Shared/gpu/phxboot-off` | 跳过 `phx-v2` 启动自举 |
| `/Users/Shared/gpu/phxzc-off` | 禁用 DCN 零拷贝扫描输出 |
| `/Users/Shared/gpu/phxzc-async-off` | 禁用第 3 层异步零拷贝工作线程 |
| `/Users/Shared/gpu/phxhwcursor-off` | 禁用 BAR0 VRAM 硬件光标 |
| `/Users/Shared/gpu/phxpm-off` | 禁用 GPU 功耗管理 / `PhxCPPC` 调优 |
| `/Users/Shared/gpu/phxvcn-off` | 禁用 VCN 4.0.2 固件暂存与 VideoToolbox 路径 |
| `/Users/Shared/gpu/phxsdma-off` | 拒绝可选的 SDMA0 解除暂停 |
| `/Users/Shared/gpu/phxgfxoff-off` | 拒绝可选的 GFXOFF 门禁 |

### 紧急回滚

- **回滚 setup / setup 失败事务（使用命令打印的真实备份路径）：**
  ```sh
  # 使用 setup 打印的实际备份目录，其中包含 manifest.json
  sudo ./nullarc-ctl rollback --backup-dir /private/var/db/nullarc-ctl/setup-backups/setup-<stamp>-<pid> --apply
  ```
  在已校验备份完整时，该命令按逆序恢复已快照的变更条目（被替换文件、原先不存在的路径、符号链接、配置、信任列表、AuxKC、缓存与可选变更）并做校验；重复执行会将已恢复项验证为 no-op。若备份缺失/损坏或最终写入同步失败，回滚会报告失败并保留证据，而不是声称成功。离线 fake-root 测试时加 `--root <fake-root>`（打印的命令会自动包含）。
- **撤销 OpenCore 修补：** `oc-patch` 会打印精确回滚命令（从 `<backup-dir>` 恢复带时间戳的 `config.plist` 与被替换的 kext）。
- **回滚原子驱动切换：**
  ```sh
  sudo ./nullarc-ctl rollback --backup-dir /private/var/db/nullarc-ctl/swap-<stamp> --apply
  ```
- **旧版失败且无备份安装的恢复边界：** 没有持久 manifest/原始备份的旧版失败状态（含历史上 `--aux-path` 部分失败与旧驱动删除）无法自动重建。**不要**盲目重试 setup 或指望重启修复；请用 `preflight`/`doctor` 检查，使用变更前备份恢复（可启动 USB EFI、`/Library/Extensions`、`/Library/KernelCollections/AuxiliaryKernelExtensions.kc`、Time Machine），或从已校验发布包按 `setup --dry-run` → `setup --apply` 干净重装。仅在 `--apply` 验证成功后重启。
- **若自动回滚失败：** 备份目录、`manifest.json`、`rollback-failed.json` 与活动标记会保留为证据；修复根因后执行打印的 `rollback --backup-dir <real-backup-path> --apply`。恢复前请勿删除证据或启动新事务。
- **恢复救援（macOS 恢复终端，零依赖）：**
  ```sh
  tools/recovery-rescue.sh --help
  tools/recovery-rescue.sh --safe-mode
  tools/recovery-rescue.sh --restore-backup
  tools/recovery-rescue.sh --restore-efi
  ```
- **USB EFI 兜底：** 使用备份 USB EFI 启动（禁用 `PhxBringup.kext` / `NMTrust.kext`），再从变更前备份恢复 `/Library/Extensions` 与 `AuxiliaryKernelExtensions.kc`。

### macOS 小版本 OTA 更新

macOS 小版本更新可能清空 `CoreTypes/.../PhxGPU` 并重建 AuxKC。请使用 OCLP 风格的 park/restore 流程：

```sh
# 更新前：快照并停放紧急开关（先 dry-run，再 --apply）
sudo ./nullarc-ctl unpatch --backup-dir /private/var/db/nullarc-ctl/pre-ota --park --dry-run
sudo ./nullarc-ctl unpatch --backup-dir /private/var/db/nullarc-ctl/pre-ota --park --apply

# 运行“软件更新”并重启进入更新后的 macOS

# 更新后：恢复 PhxGPU、NMTrustList、5-kext AuxKC 与 boot_args 密封
sudo ./nullarc-ctl repatch --release-dir . --dry-run
sudo ./nullarc-ctl repatch --release-dir . --apply
./nullarc-ctl doctor
```

完整流程见 **[无缝升级与 OTA](SEAMLESS-UPGRADE-AND-OTA.md)**；交互式菜单可运行 `scripts/install.sh --menu`。

### 可选功能

- **10-bit SDR（`ARGB2101010`）** — 实时开关，默认关闭：
  ```sh
  sudo sysctl -w debug.phxfb_10bit=1
  ```
- **`DUPF` 性能档位** — `PhxCPPC.kext` 白名单 OEM DYTC 模式（`DYTC_BOOT_MODE=dupf`，可选启用）。
- **合并 4 个 LaunchDaemon** 为 `local.nullarc.boot` + `/Library/Preferences/local.nullarc.conf`（先 dry-run）：
  ```sh
  sudo ./nullarc-ctl daemon-consolidate --dry-run
  sudo ./nullarc-ctl daemon-consolidate --apply
  ```

### 不属于 NullArc 的部分

- **音频：** macOS Tahoe 需要恢复 `AppleHDA.kext`（例如通过 OCLP）并配合 `AppleALC`；NullArc 不再分发 Apple 二进制文件。
- **Wi-Fi / 蓝牙 / 电池：** 由标准黑苹果 kext 处理（例如 Intel AX210 上的 `ForbiddenItlwm` + `BTLEAdvFixup`，`VirtualSMC` / `SMCBatteryManager`）。见 [`hardware/REQUIRED_KEXTS.md`](../hardware/REQUIRED_KEXTS.md)。
- **外接显示器 / S0ix 睡眠：** 暂缓范围（见 README 路线图）。

### 不可妥协的安全红线

- **仅限原子替换：** 绝不可原地覆盖或对运行中的 `NVMTLDriver.bundle` 执行 `codesign`；使用 `nullarc-ctl swap`（`renamex_np(RENAME_SWAP)`）。
- **保留 `nvrm610.conf` inode：** 必须原地写入（`O_WRONLY | O_TRUNC`）。
- **保持严格 AMFI 与 AuxKC 完整：** 不用 `AMFIPass.kext`，不用 `amfi=0x80`；`trust-sync` 保留全部 5 个必需 AuxKC kext，绝不把 `PhxBringup.kext` 放入 AuxKC。
- **锁定 `kKextBuild=36` 与 Wave32 互锁：** 严禁关闭 `NVMTL_COMPUTE_WAVE_SIZE=32` / `RADV_PERFTEST=cswave32`。
- **任何 `boot-args` 变更后必须重封：** `nullarc-ctl reseal --apply`（或让 `setup --efi` 自动完成）。

</details>

---

**下一步：** [统一 CLI 参考（`nullarc-ctl`）](NULLARC-CTL.md) · [硬件兼容列表](HCL.md) · [无缝升级与 OTA](SEAMLESS-UPGRADE-AND-OTA.md) · [免 `phxdebug=1` 内核自举](INKERNEL-MESBOOT-NO-PHXDEBUG.md)
