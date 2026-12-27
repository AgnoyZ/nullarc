<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/brand/nullarc-logo-dark.svg">
  <img src="assets/brand/nullarc-logo-light.svg" alt="nullarc" width="420">
</picture>

<p>
  <strong>Полный графический стек RDNA 3 (AMD Radeon 780M / <code>gfx1103</code>) для macOS Tahoe 26</strong><br>
  Ядерная инициализация v2 · DCN 3.1.4 120 Гц zero-copy вывод · Metal через RADV и нативный GFX11 (AIR → NIR → ACO)<br>
  Аппаратные VCN 4.0.2 VideoToolbox · датчики Zen 4 SMC · строгий AMFI macOS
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
  <a href="#возможности">Возможности</a> ·
  <a href="#состояние-компонентов">Статус</a> ·
  <a href="#архитектура">Архитектура</a> ·
  <a href="#совместимость-оборудования">Оборудование</a> ·
  <a href="#быстрый-старт">Быстрый старт</a> ·
  <a href="#сборка-и-офлайн-тестирование">Сборка и тесты</a> ·
  <a href="#документация">Документация</a> ·
  <a href="#дорожная-карта">Планы</a> ·
  <a href="https://github.com/AgnoyZ/nullarc/releases">Релизы</a>
</p>

<p>
  <a href="README.md">English</a> · <a href="README_ZH.md">简体中文</a> · <b>Русский</b>
</p>

</div>

---

## Возможности

- **120 Гц рабочий стол Metal и zero-copy вывод** — WindowServer компонует на Radeon 780M через DCN 3.1.4 с асинхронным zero-copy переключением Layer-3, HiDPI `SurfaceShare`, аппаратным курсором в 128 KiB BAR0 VRAM (двойная буферизация), опциональным 10-bit SDR (`ARGB2101010`) и точным восстановлением подсветки eDP.
- **Два пути Metal: Mesa RADV + нативный GFX11** — сохранённая полезная нагрузка `v0.13.0` поставляет production-путь Metal-over-Vulkan (Mesa RADV) с аппаратным ray tracing (`512/512` попаданий), постоянным проверенным кэшем шейдеров и профилями синхронизации для приложений, а также опциональный бэкенд **нативного GFX11 PM4 + AIR → NIR → ACO** (`libnullarc_air_nir.dylib`), проверенный на реальном железе для compute, смешанных Render+Blit CB, multi-pass RTT в одном CB, оконного present и матрицы **10/10 нативно (0 откатов на RADV)** Wave 17/18B. Холодное декодирование AIR в production по-прежнему использует входящий `air-runtime/libLLVM.dylib`.
- **Аппаратные медиа VCN 4.0.2 VideoToolbox** — аппаратное декодирование (H.264, HEVC 8-bit и Main10 P010, 1080p AV1) и кодирование (H.264, HEVC 8-bit и Main10 P010) на когерентной high-UMA арене 128 MiB (с опциональной динамической поддержкой GPUVM BO) и автоматическое внедрение в GUI без `dlopen` (WindowServer исключён).
- **Загрузка в ядре без `phxdebug=1` и строгий AMFI macOS** — размещение прошивки PSP и запуск MES/KIQ выполняются внутри `PhxBringup.kext` (`kKextBuild=36`, селекторы 128/129) при минимальном runtime SIP (`0x803`), а `NMTrust.kext` + AuxKC `NMTrustList.kext` обеспечивают белый список CDHash и путей, принадлежащих root, **без `AMFIPass.kext` и без `amfi=0x80`**.
- **Термометрия, питание и наблюдаемость ядра Zen 4** — `SMCPhxSensor.kext` отдаёт 26 ключей AppleSMC только для чтения без единого `wrmsr`; `PhxBringup` предоставляет 12 KiB кольцевой буфер логов ядра только для root (`phx_log_dump`) и телеметрию SMU 13.0.4 STAPM/STT; `PhxCPPC.kext` добавляет настройку производительности OEM DYTC.
- **Автономный установщик `v0.14.0` (бинарники `v0.13.0` сохранены)** — в корне релизного архива добавлены `./nullarc-ctl`, `./install.sh` (тонкая обёртка для `./nullarc-ctl setup "$@"`, по умолчанию `--dry-run`), встроенный `tools/nullarc_ctl/` (включая `transaction.py`) и `tools/security/gen-cdhash-manifest.py`. Все 56 сохранённых записей полезной нагрузки `v0.13.0` побайтно идентичны; проверка `v0.14.0` проводилась только офлайн и не заявляет проверку на реальном железе.
- **Безопасные атомарные операции и офлайн-тестирование** — `tools/nullarc-ctl` по умолчанию работает в `--dry-run`, атомарно подменяет живые бандлы Metal через `renamex_np(RENAME_SWAP)`, защищает набор из 5 обязательных kext в AuxKC, создаёт долговечные fsync-резервные копии с автоматическим обратным откатом и командами восстановления, а также поставляется вместе с детерминированным CPU-only офлайн-CI (`tools/nullarc_offline_ci.py --list` показывает актуальный каталог наборов) и линтером приватности/PII.

---

## Состояние компонентов

> **Область проверки.** Результаты на оборудовании относятся к драйверу `v0.13.0`, сохранённому в `v0.14.0`. Новый установщик и независимый путь Native Metal в `main` проверялись отдельно в офлайн-тестах. Этот путь пока не входит в релиз.

| Подсистема | Статус | Проверенные возможности и честные границы |
|---|---|---|
| **Ядерная загрузка и безопасность** | ✅ Проверено на железе | Запуск PSP/MES в ядре без `phxdebug=1` (`kKextBuild=36`), запечатанный `boot_args_sha256`, минимальный SIP `0x803`, строгий AMFI (`NMTrust` + `NMTrustList`). |
| **Дисплей DCN 3.1.4 120 Гц** | ✅ Проверено на железе | Асинхронный zero-copy Layer-3, масштабируемый HiDPI `SurfaceShare`, аппаратный курсор в 128 KiB BAR0 VRAM, восстановление подсветки, опциональный 10-bit SDR (`debug.phxfb_10bit`). |
| **Metal через Mesa RADV** | ✅ Проверено на железе | Повседневный рабочий стол и 3D-приложения, проверенные кэши `NVC1`/`ag1`/`vkpipe1`, аппаратный RT (`VK_DESCRIPTOR_TYPE_MUTABLE_EXT`), полный VRAM heap `4800 MiB`, Wave32 interlock для compute, `app-profiles.conf`. |
| **Нативный GFX11 Compute и Blit** | 🧪 Опционально · Проверено на железе | `NVMTL_COMPUTE_BACKEND=native`: асинхронный конвейер VMID-B depth-16, P0 zero-copy (`1.50–1.63×` к RADV), P1 MEC indirect dispatch, P2 2D-текстуры, P3 MEC CP-DMA blit и смешанные CB. |
| **Нативный GFX11 Render G2** | 🧪 Опционально · Проверено на железе | `NVMTL_RENDER_G2=1`: multi-pass RTT в одном CB (включён по умолчанию в G2), `135/135` нативных draw в реальных приложениях, MTKView `8/8`, оконный present (`surfshare_live_end=0`), матрица Wave 17/18B **10/10 нативно / 0 откатов** при `FC=1 GFX_TEX_EXT=1`. |
| **Native Metal (`main`)** | 🧪 Только офлайн | Строгий путь AIR поддерживает декодирование, создание конвейеров и подготовку команд для ограниченного набора вычислительных и графических шейдеров. По умолчанию отключён. |
| **Stage 3 AIR → NIR → ACO** | 🧪 Опционально · Проверено на железе | Опциональная `libnullarc_air_nir.dylib` (Graphics ABI v2: 6 экспортов, 3 зависимости `/usr/lib`): compute и графические VS/PS, tiled depth (`SW_64KB_Z_X`), бит-точный `fc_matrix` для нескольких типов; в сохранённой нагрузке `v0.13.0` `FC` / `GFX_TEX_EXT` остаются опциональными exact-`"1"`. Пересборка требует внешнего дерева Mesa; холодное AIR-декодирование в production использует входящий LLVM (без заявлений об автономности). Ограниченные тесты `#269` только офлайн, на рукописных фикстурах (без Mesa — проверка метаданных; компиляция фронтенда только при `MESA_DIR`/`MESA_BUILD`). |
| **VCN 4.0.2 VideoToolbox** | ✅ Проверено на железе | Декодирование H.264 / HEVC / Main10 P010 / 1080p AV1; кодирование H.264 / HEVC; автоматическое внедрение в GUI (`NVMTL_VCNVT=1`). VP9 упирается в границу VT broker macOS x86_64 `-12906`; кодирование с B-кадрами отложено. |
| **Питание, датчики и кольцевой лог** | ✅ Проверено на железе | `SMCPhxSensor` 1.2.1 (26 ключей SMC только для чтения, 0 `wrmsr`), кольцевой лог 12 KiB в `PhxBringup` + `phx_log_dump`, sysctl SMU 13.0.4 STAPM/STT, `PhxCPPC` 1.0.4 OEM DYTC (`DUPF`). Простой GFXOFF остаётся опциональным (`debug.phx_gfxoff=0`). |
| **SceneKit 1x и 4x MSAA** | 🚧 В работе / отложено | SceneKit 1x отрисовывается через откат на RADV; оставшиеся нативные блокеры (`air.arg_unused` / разреженные слоты буферов, Managed-память VMID-B, когерентность shadow-diff, `PS SPI_BARYC_CNTL`) отслеживаются офлайн без новых заявлений о железе; 4x MSAA остаётся fail-closed (`0x400`/`0x800`) до Wave 19. |
| **Внешние дисплеи и S0ix** | ⏸️ Отложено | Многовыводной вывод по HDMI / USB-C DP и системный сон/пробуждение S0ix отложены. |

> [!NOTE]
> **Контракт проверки:** офлайн-тесты (ASan/UBSan C/C++ и Python-наборы) никогда не дают права на заявление о приёмке на железе. Все строки **«Проверено на железе»** выше относятся к историческим прогонам на реальном Radeon 780M сохранённой нагрузки `v0.13.0` без сбоев GPU, без `device_lost` и с `tools/nullarc_health_check.py --strict` **8/8 PASS**.

<details>
<summary><b>Проверенная эталонная конфигурация (<code>v0.13.0</code> + <code>main</code> Wave 18B; историческая, для <code>v0.14.0</code> заново не проверялась)</b></summary>

- **Эталонный хост:** Lenovo ThinkBook 16 G6+ AHP — AMD Ryzen 7 8845H (Hawk Point, Zen 4), **Radeon 780M** (`0x1002:0x1900`, `gfx1103`, GC 11.0.1 / DCN 3.1.4 / VCN 4.0.2 / SMU 13.0.4), 2560×1600 @ 120 Гц eDP, macOS Tahoe 26 (`Darwin 25`, `x86_64`), строгий AMFI + минимальный SIP `0x803`.
- **Последний релиз:** [`v0.14.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.14.0) (2026-12-26, коммит тега `7de0bfa`, PR #267) — автономный транзакционный установщик на сохранённой нагрузке `v0.13.0`; 68 записей манифеста (66 обычных файлов + 2 симлинка), 56/56 записей нагрузки `v0.13.0` побайтно идентичны, чистый 9-CDHash `NMTrustList.kext`; **только офлайн-проверка** (144 теста, включая 32 теста транзакций установщика, воспроизводимость, аудит приватности и безопасное распаковывание) **без заявлений о проверке на реальном железе**. Подробности — в связанных заметках к GitHub-релизу.
- **Историческая базовая версия:** [`v0.13.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.13.0) (Waves 15–18A, `02892a1e`, чистый 9-CDHash `NMTrustList.kext` в релизном пакете, 56/56 `MANIFEST`). Архив `v0.14.0` сохраняет эти бинарники без изменений; доказательства работы на железе унаследованы из [docs/RELEASE-v0.13.0.md](docs/RELEASE-v0.13.0.md) и для `v0.14.0` заново не проверялись.
- **Историческая приёмка `main` на железе (Wave 18B, `0bde7dfc`):**
  - `NVMTLDriver.bundle` (`4220FE42`), `libnullarc_air_nir.dylib` (`E9C202C9`, 6 экспортов / 3 зависимости `/usr/lib`)
  - `PhxBringup.kext` v2 (`2B1E2E5B`, `kKextBuild=36`, 181/256 sysctl OID, `phx-debug=No`), `PhxAccel.kext` 0.3 (`FCEA4C07`), `NMTrust.kext` 1.0.0 (`E5E800F4`), `SMCPhxSensor.kext` 1.2.1 (`C2B91AF3`), `PhxCPPC.kext` 1.0.4 (`48ED9675`)
  - **82/82 `GATE_OK`** в 41 прогоне с защитными гейтами, **0** сбоев GPU / **0** `device_lost` / **0** `mem_ref_pt`, 0 ошибок ядра в `phx_log_dump`, `nullarc_health_check.py --strict` **8/8 PASS**; офлайн-CI на момент того прогона был зелёным (актуальный динамический каталог: `python3 -B tools/nullarc_offline_ci.py --list`).
- **Независимый Native Metal в `main`.** На момент слияния [#282](https://github.com/AgnoyZ/nullarc/pull/282) прошли **107 из 107 наборов офлайн-тестов**. Охват реальных шейдеров Apple AIR и чтение пикселей с GPU ещё предстоит проверить.

</details>

---

## Архитектура

### Драйвер в релизе `v0.14.0`

```mermaid
flowchart TD
  apps["Приложения macOS · WindowServer · VideoToolbox"] -->|Metal| plugin["NVMTLDriver.bundle<br/>Metal-over-RADV · нативный GFX11 G2/Compute · авто VCNVT"]

  plugin -->|"По умолчанию: AIR → SPIR-V"| xlate["libnvmtl_translate.dylib"]
  xlate --> radv["Mesa RADV<br/>libvulkan_radeon.dylib"]
  radv -->|"IOKit User Client (VMID A)"| bringup

  plugin -->|"Опционально: AIR → NIR → ACO"| airnir["libnullarc_air_nir.dylib<br/>Graphics ABI v2 (6 экспортов / 3 системные библиотеки)"]
  airnir -.->|"GFX11 Wave32 ISA"| plugin
  plugin -->|"Опционально нативный PM4 (VMID B)"| bringup["PhxBringup.kext (v2, kKextBuild=36)<br/>PSP/MES в ядре · SMU13 · GPUVM · VCN 4.0.2 · кольцевой лог"]

  apps -->|VideoToolbox| vcnvt["libphxvcnvt.dylib<br/>H.264 · HEVC · Main10 · AV1"]
  vcnvt -->|"Когерентная UMA / динамический GPUVM"| bringup

  plugin -->|IOAccelerator| accel["PhxAccel.kext<br/>NMXAccel · PhxAMDFB · PhxAGDC"]
  accel -->|"Асинхронный zero-copy Layer-3 + VRAM-курсор"| panel["Панель eDP · DCN 3.1.4 (120 Гц)"]
  bringup --> gpu[("AMD Radeon 780M (gfx1103)")]

  smc["SMCPhxSensor.kext (26 ключей SMC)<br/>+ PhxCPPC.kext (OEM DYTC)"] -.->|"VirtualSMC / ACPI"| host["Термоконтроль и питание macOS"]
  nmtrust["NMTrust.kext + NMTrustList.kext"] -.->|"Белый список CDHash строгого AMFI"| plugin
  ops["tools/nullarc-ctl"] -.->|"doctor · diag · swap · trust-sync · OTA"| plugin
```

### Основные компоненты

| Компонент | Куда устанавливается | Исходники | Назначение |
|---|---|---|---|
| **`PhxBringup.kext`** (v2) | OpenCore `EFI/OC/Kexts` | [`src/phxbringup/v2`](src/phxbringup/v2), [`src/phxbringup/core`](src/phxbringup/core) | Размещение прошивки PSP и запуск MES/KIQ в ядре (селекторы 128/129, без `phxdebug=1`), GPUVM на процесс, UMA-пул VRAM 4 GiB, CSPRNG `SurfaceShare`, телеметрия SMU 13.0.4 STAPM/STT, кольцевой лог 12 KiB для root и движок VCN 4.0.2 (`kKextBuild=36`). |
| **`PhxAccel.kext`** (0.3) | AuxKC (`/Library/Extensions`) | [`src/phxaccel`](src/phxaccel) | IOAccelerator `NMXAccel`, асинхронный zero-copy вывод `PhxAMDFB` Layer-3, аппаратный VRAM-курсор 128 KiB BAR0, динамическое переключение 10-bit SDR, автомат подсветки, размеры по EDID и `PhxAGDC`. |
| **`NMTrust.kext` + `NMTrustList.kext`** | OpenCore `EFI/OC/Kexts` + AuxKC | [`src/nmtrust`](src/nmtrust) | Плагин Lilu, перехватывающий `mac_file_check_library_validation` / `mac_file_check_mmap` и разрешающий только проверенные CDHash драйверов в путях root, сохраняя строгий AMFI во всей системе. |
| **`SMCPhxSensor.kext`** (1.2.1) | OpenCore `EFI/OC/Kexts` | [`src/smcphx`](src/smcphx) | Read-only плагин датчиков VirtualSMC: 26 ключей температуры, мощности и вентиляторов Zen 4 через SMN и RAPL RDMSR (ноль `wrmsr`). |
| **`PhxCPPC.kext`** (1.0.4) | OpenCore `EFI/OC/Kexts` | [`src/phxcppc`](src/phxcppc) | Ограниченное управление boost/EPP CPPC и переключение разрешённых OEM-режимов DYTC (`DUAP` / `DUPF` / `DUBT`). |
| **`NVMTLDriver.bundle`** | `CoreTypes/.../PhxGPU` (симлинк из `/Library/GPUBundles`) | [`src/nmplugin`](src/nmplugin) | Плагин Metal-over-RADV + опциональный нативный GFX11 Compute (P0–P3), Render G2 (multi-pass RTT, оконный present, смешанные CB), HWRT mutable descriptors, проверенные кэши шейдеров, Wave32 NN interlock, `app-profiles.conf` и авто-внедрение GUI VCNVT. |
| **`libnullarc_air_nir.dylib`** | `PhxGPU/nvmtl` | [`tools/stage3_air_nir_poc`](tools/stage3_air_nir_poc), [`src/nmplugin/nvmtl_air_nir_abi.h`](src/nmplugin/nvmtl_air_nir_abi.h) | Опциональный компилятор Stage 3 AIR → NIR → ACO (Graphics ABI v2: 6 экспортируемых C-символов, 3 зависимости `/usr/lib`) для GFX11 Wave32 compute и графических VS/PS; пересборка требует внешнего дерева Mesa (8 предсобранных статических библиотек). |
| **`libphxvcnvt.dylib`** | `PhxGPU/nvmtl` (встроена в бандл) | [`src/vcn`](src/vcn), [`src/vcn_plugin_bundle`](src/vcn_plugin_bundle) | Аппаратный декодер VCN 4.0.2 VideoToolbox (H.264 / HEVC / Main10 / AV1) и кодировщик (H.264 / HEVC / Main10 P010). |
| **`libvulkan_radeon.dylib`** | `PhxGPU/nvmtl` | Mesa + [`mesa-patches-phoenix`](mesa-patches-phoenix) | Mesa RADV для `gfx1103` с Darwin winsys и полным доступом к VRAM heap `DEVICE_LOCAL`. |
| **`tools/nullarc-ctl`** / **`./nullarc-ctl`** | CLI / LaunchDaemons (`./nullarc-ctl` + `./install.sh` в корне архива `v0.14.0+`) | [`tools/nullarc-ctl`](tools/nullarc-ctl), [`tools/nullarc_ctl`](tools/nullarc_ctl) | CLI операций на чистом Python 3 (stdlib: `preflight`, транзакционный `setup`, `oc-patch`, `doctor`, `diag`, `ota-check`, `reseal`, `trust-sync`, атомарные `swap`/`rollback`, `install`/`unpatch`/`repatch`, `daemon-consolidate`, `menu`); корневой `./install.sh` — тонкая обёртка `setup "$@"`. |

> `libnvmtl_translate.dylib` (Metal AIR → SPIR-V, LGPL-3.0, на основе `metal2vulkan`) поставляется предсобранной в составе плагина NullMoth. Префикс `NVMTL` также пришёл из NullMoth — к драйверам NVIDIA это отношения не имеет.

### Целевая архитектура независимого Native Metal

`NVMTLDriver.bundle` реализует API Metal в пользовательском пространстве. В релизе по умолчанию используется RADV, а для холодного декодирования AIR нужны `air-runtime/libLLVM.dylib` или `air-opt`. Ниже показана целевая архитектура независимого пути.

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

**Офлайн-проверка до этапа 2L включительно.** Вручную подготовленный биткод охватывает чтение, сложение и запись в буфер, а также треугольник с координатами из вершинного буфера. Тесты проверяют результат Mesa NIR/ACO, создание конвейеров Objective-C и подготовку PM4. Покрытие треугольника проверено на CPU. Остаётся проверить AIR от компилятора Apple и выполнение на GPU.

[2I Вычисления](docs/item323-air-compute-capture.md) · [2J Проверка Apple AIR](docs/item324-air-real-compute-acceptance.md) · [2K Рендеринг](docs/item325-air-render-capture.md) · [2L Треугольник](docs/item326-air-triangle.md)

**Критерии приёмки.** Драйвер должен собираться и работать без `metal2vulkan`, среды выполнения Vulkan (включая RADV и Turnip) и `libLLVM`. Проверяются статические компоненты, прямые и транзитивные зависимости, динамическая загрузка и резервные пути. Без этих зависимостей нужно проверить результаты вычислений и пиксели на GPU.

---

## Совместимость оборудования

Полный список PCI ID, версий прошивок и границ поддержки — в **[списке совместимости (`docs/HCL.md`)](docs/HCL.md)**.

| Уровень | GPU / APU | PCI ID | Статус |
|---|---|---|---|
| **Tier 1 · Проверено** | AMD Radeon 780M (Hawk Point · Ryzen 7 8845H) | `0x1002:0x1900` (`gfx1103`) | Основной проверенный эталон на macOS Tahoe 26 (120 Гц eDP, строгий AMFI, VCN 4.0.2, нативный GFX11). |
| **Tier 1 · Сопоставлено** | AMD Radeon 780M (Phoenix1 · Ryzen 7 7840HS/U) | `0x1002:0x15bf` (`gfx1103`) | Архитектурно совпадает (`GC 11.0.1 / DCN 3.1.4 / VCN 4.0.2 / SMU 13.0.4`); проверьте белый список хоста в релизной сборке. |
| **Tier 2 / 3 · Экспериментальные и планируемые** | Radeon 760M / 740M / 890M / RX 7000 | См. [docs/HCL.md](docs/HCL.md) | Занесены в `src/common/phx_hw_profiles.c`; fail-closed до отдельной работы на железе. |
| **Не поддерживается** | GPU не RDNA 3/3.5 или дискретные GPU с 256 MiB Small-BAR | — | Не поддерживаются. |

---

## Быстрый старт

### 1. Предварительные условия и проверка восстановления

Перед любым изменением живой системы подготовьте путь отката и проверьте совместимость:

- **Поддерживаемый хост:** Radeon 780M (`gfx1103`; `0x1002:0x1900` проверено, `0x1002:0x15bf` архитектурно сопоставлено), macOS Tahoe 26 (`x86_64`), загрузка через OpenCore с рабочими `Lilu.kext` и `VirtualSMC.kext`.
- **Резервные копии:** загрузочная USB-копия рабочего EFI, а также копии `/Library/Extensions` и `/Library/KernelCollections/AuxiliaryKernelExtensions.kc` с меткой времени.
- **Монтирование EFI (опционально):** монтируйте OpenCore EFI по явному пути (например, `/Volumes/EFI`), только если используете `setup --efi` или `oc-patch`.
- **Предупреждение о восстановлении:** `setup --apply` транзакционен и перед первым живым изменением снимает долговечную резервную копию (по умолчанию `/private/var/db/nullarc-ctl/setup-backups/setup-<timestamp>-<pid>/`). Старые неудачные установки без долговечных резервных копий (например, исторический частичный сбой `--aux-path` или удалённый драйвер без копии) **нельзя** откатить автоматически; не повторяйте `setup` вслепую и не рассчитывайте, что перезагрузка исправит наполовину применённое состояние.

### 2. Загрузка и проверка (`v0.14.0`)

Скачайте файлы в новый приватный каталог, проверьте каждый файл из `SHA256SUMS.txt`, распакуйте архив и войдите в его корневой каталог. **При любой ошибке остановитесь** — цепочка `&&` прерывается до распаковки; не переходите к шагам установки.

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

`SHA256SUMS.txt` покрывает архив, `MANIFEST.txt` и `RELEASE_NOTES.md`; все три файла скачиваются до проверки, а `&&` не допускает распаковку после любого сбоя загрузки или контрольной суммы (для новых релизов замените тег версии и имя файла). В корне архива находятся `./nullarc-ctl`, `./install.sh`, `tools/nullarc_ctl/` (включая `transaction.py`) и сохранённые каталоги полезной нагрузки `v0.13.0`; `install/install.sh` и `install/uninstall.sh` — сохранённые устаревшие файлы. Проверяемый [scripts/install.sh](scripts/install.sh) в репозитории — опциональная альтернатива для загрузки, проверки и распаковки релиза с запуском `preflight` + `setup --dry-run`; изучите его в репозитории перед использованием.

### 3. Проверьте Dry-Run и только затем выполните Apply

В распакованном каталоге архива корневой `./install.sh` — тонкая обёртка для `./nullarc-ctl setup "$@"`; оба по умолчанию работают в **`--dry-run`** и изменяют систему только при явном `--apply`. Выберите **один** путь — обычный setup или setup с EFI (`--efi /Volumes/EFI`) — и не запускайте оба.

**Обычный путь (без патча EFI в этом проходе).** Сначала просмотрите план:

```sh
sudo ./install.sh                        # по умолчанию --dry-run; эквивалент: sudo ./nullarc-ctl setup --dry-run
```

Изучите планируемые изменения и команду отката/восстановления. Только если план одобрен, явно выполните apply:

```sh
sudo ./install.sh --apply                # явный apply; эквивалент: sudo ./nullarc-ctl setup --apply
```

**Путь с EFI (взаимоисключающая альтернатива).** Примонтируйте OpenCore EFI по явному пути и просмотрите объединённый план setup + EFI:

```sh
sudo ./install.sh --efi /Volumes/EFI     # по умолчанию --dry-run с планом EFI; эквивалент: sudo ./nullarc-ctl setup --efi /Volumes/EFI --dry-run
```

Изучите план системы и план EFI. Только если оба одобрены, явно выполните apply:

```sh
sudo ./install.sh --efi /Volumes/EFI --apply   # явный apply; эквивалент: sudo ./nullarc-ctl setup --efi /Volumes/EFI --apply
```

- Передавайте флаги setup напрямую `./install.sh` (`--efi`, `--backup-dir`, `--apply`); не передавайте обёртке подкоманду `setup`. Не запускайте дополнительно `./nullarc-ctl setup` или `oc-patch` в том же проходе: обёртка уже вызывает `setup`, а `setup --efi` уже выполняет `oc-patch` + перезапечатывание. Избегайте двойного применения.
- **CLI и устаревший скрипт:** `./nullarc-ctl` — полный CLI (`preflight`, `setup`, `oc-patch`, `doctor`, `menu`, `rollback`, …). `install/install.sh` в архиве (`--windowserver`, `--check`) сохранён байт-в-байт из `v0.13.0` только для совместимости; это не транзакционный путь, и его нельзя использовать для новых установок. В чекауте репозитория используйте `tools/nullarc-ctl` (`tools/nullarc-ctl.sh` — устаревшая обёртка совместимости).
- **Старые релизы:** архивы `v0.13.0` не содержат CLI; из чекаута репозитория запустите `sudo tools/nullarc-ctl setup --release-dir /path/to/nullarc-v0.13.0-macos26-x86_64 --dry-run`, изучите план и только при одобрении повторите ту же команду с `--apply`, соблюдая те же предварительные условия и предупреждение о восстановлении.
- **Транзакционное поведение:** `setup --apply` до первого живого изменения проверяет совместимость, целостность, подписи, образы доверия, обязательные бандлы, полный argv `kmutil` (`-A`/`--auxiliary-path`, никогда `--aux-path`) и опциональные `--efi` / `--consolidate-daemons`. Он готовит, линтит, подписывает и проверяет `NMTrustList.kext` в staging, собирает и проверяет кандидата AuxKC в staging перед атомарной публикацией; резервные копии и manifest JSON/TSV сбрасываются на диск (fsync) с отказом при ошибке; существующие замены того же типа используют `renamex_np(RENAME_SWAP)`, живой драйвер никогда не перезаписывается и не подписывается на месте, а `nvrm610.conf` сохраняет inode. Сбои до первого живого изменения чисто прерываются; более поздние сбои запускают автоматический проверенный обратный откат, когда это возможно. Прерванные предыдущие setup проверяются и откатываются при следующем `--apply`; dry-run только показывает план и при проблеме отказывает с командой восстановления.
- **Откат и границы восстановления:** `setup` печатает точную команду восстановления с **фактическим каталогом резервной копии**, который он создал (по умолчанию `/private/var/db/nullarc-ctl/setup-backups/setup-<timestamp>-<pid>/`, внутри `manifest.json`, `manifest.tsv`, проверенные `files/` и артефакты staging). Используйте именно напечатанный путь:

```sh
sudo ./nullarc-ctl rollback --backup-dir "<actual-backup-dir-printed-by-setup>" --apply
```

  Если автоматический откат не удался, сохраните каталог резервной копии, `manifest.json`, `rollback-failed.json` и активный маркер как доказательства и выполните напечатанную команду (не удаляйте доказательства и не начинайте новую транзакцию). Для старых частичных установок без долговечных резервных копий автоматический откат невозможен: проверьте состояние через `./nullarc-ctl preflight` и `./nullarc-ctl doctor`, восстановитесь из проверенного релиза, Time Machine или загрузочной резервной копии EFI либо выполните чистую установку после изучения `setup --dry-run`; перезагружайтесь только после проверенного успешного `--apply`.

### 4. Перезагрузка и проверка

После проверенного успешного `--apply` перезагрузитесь вручную, когда будете готовы, затем вернитесь в распакованный каталог релиза (путь, напечатанный `mktemp -d`, затем `nullarc-v0.14.0-macos26-x86_64`) и выполните проверки:

```sh
./nullarc-ctl doctor          # HEALTHY: PASS=… WARN=0 FAIL=0
./nullarc-ctl menu            # или интерактивное меню онбординга
./nullarc-ctl ota-check       # опциональный аудит готовности к OTA
```

### 5. Опционально: отдельное патчирование OpenCore EFI (`oc-patch`)

Используйте только если вы **не** применяли `setup --efi`; иначе пропустите (не патчите дважды). В распакованном каталоге релиза сначала просмотрите план:

```sh
sudo ./nullarc-ctl preflight --efi /Volumes/EFI
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --dry-run
```

Изучите diff и напечатанную команду отката. Только после проверки явно выполните apply:

```sh
sudo ./nullarc-ctl oc-patch --efi /Volumes/EFI --release-dir . --apply
```

`oc-patch` ставит `NMTrust.kext` сразу после `Lilu.kext`, включает `PhxBringup.kext` (`MinKernel 25.0.0`) и `SMCPhxSensor.kext`, отключает `AMFIPass.kext`, задаёт `boot-args` как `phx780m=1 phx_uma_vram=2` (строгий AMFI, без `phxdebug=1`), устанавливает `csr-active-config = 03080000` (`0x803`), включает `NVRAM → Delete` и задаёт `SecureBootModel = Disabled` — всё за `--dry-run`-диффом, резервными копиями, проверкой `plutil -lint`/`ocvalidate` и атомарной заменой. Ручная шпаргалка — в **[docs/INSTALL.md](docs/INSTALL.md)**.

> [!IMPORTANT]
> **Обязательные правила безопасности**
> - **Только атомарная замена:** никогда не перезаписывайте и не запускайте `codesign` для живого `/System/.../NVMTLDriver.bundle` на месте (это вызывает `SIGBUS` в WindowServer). Подготовьте, подпишите в staging и атомарно замените через `./nullarc-ctl swap` (`tools/nullarc-ctl swap` из чекаута репозитория; `renamex_np(RENAME_SWAP)`).
> - **Сохраняйте inode `nvrm610.conf`:** правьте `nvrm610.conf` только на месте (`O_WRONLY | O_TRUNC`), сохраняя жёсткую ссылку между `/Library/GPUBundles/nvmtl/` и `CoreTypes/.../PhxGPU/nvmtl/`.
> - **Сохраняйте строгий AMFI и целостность AuxKC:** **не** включайте `AMFIPass.kext` и не используйте `amfi=0x80` / `amfi_get_out_of_my_way=0x1`. После любой переподписи драйвера/dylib обновляйте `NMTrustList.kext` и пересобирайте AuxKC через `./nullarc-ctl trust-sync` (`tools/nullarc-ctl trust-sync` из чекаута; сохраняя все 5 обязательных kext и никогда не добавляя `PhxBringup.kext` в AuxKC).
> - **Сохраняйте `kKextBuild=36` и перезапечатывайте `boot-args`:** `PhxV2Tables.h` должен оставаться `kKextBuild=36`. Любое изменение `boot-args` требует `./nullarc-ctl reseal` (`tools/nullarc-ctl reseal` из чекаута) или `setup --efi` для обновления `boot_args_sha256` в `startup-config.{m2,trial}.json`.
> - **Сохраняйте Wave32 interlock:** никогда не отключайте `NVMTL_COMPUTE_WAVE_SIZE=32` и `RADV_PERFTEST=cswave32` для нагрузок Apple NN/MPS (барьеры simdgroup Wave64 намертво блокируют RDNA 3).

> [!NOTE]
> **Все изменяющие команды по умолчанию работают в `--dry-run`** (`setup`, `oc-patch`, `reseal`, `trust-sync`, `swap`, `rollback`, `unpatch`, `repatch`, `install`, `daemon-consolidate`). Полные детали установки, ручная ссылка по EFI, восстановление и OTA-сценарии: **[docs/INSTALL.md](docs/INSTALL.md)** / **[docs/INSTALL_ZH.md](docs/INSTALL_ZH.md)** · **[Единый CLI (`nullarc-ctl`)](docs/NULLARC-CTL.md)**.

---

## Сборка и офлайн-тестирование

### Сборка компонентов

Требуются macOS с Xcode Command Line Tools и [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK):

```sh
# Расширения ядра
sh src/phxbringup/v2/build.sh /path/to/MacKernelSDK   # PhxBringup.kext (v2, kKextBuild=36)
sh src/phxaccel/build.sh /path/to/MacKernelSDK        # PhxAccel.kext (0.3)
sh src/nmtrust/build.sh /path/to/MacKernelSDK         # NMTrust.kext (1.0.0, плагин Lilu)
sh src/smcphx/build.sh /path/to/MacKernelSDK          # SMCPhxSensor.kext (1.2.1, плагин VirtualSMC)
sh src/phxcppc/build.sh /path/to/MacKernelSDK         # PhxCPPC.kext (1.0.4)

# Пользовательский стек Metal и VideoToolbox
sh src/nmplugin/build.sh /path/to/Vulkan-Headers/include   # NVMTLDriver.bundle
sh src/nmplugin/build-phxvcnvt.sh                          # libphxvcnvt.dylib

# Опционально: компилятор Stage 3 AIR -> NIR -> ACO (нужно внешнее дерево Mesa
# с 8 предсобранными статическими библиотеками; рецепт сборки не линкует LLVM,
# но холодное AIR-декодирование в production по-прежнему использует libLLVM)
MESA_DIR=/path/to/mesa MESA_BUILD=/path/to/mesa/build sh tools/stage3_air_nir_poc/build_dylib.sh
```

### Офлайн-CI и регрессионные наборы

Все офлайн-наборы строго CPU-only (ноль отправок на GPU, ноль изменений живого хоста) и запускаются под `nice -n 15`:

```sh
# Единый каталог офлайн-CI (динамический; --list выводит текущие наборы и группы)
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
nice -n 15 python3 -B tools/nullarc_offline_ci.py --list

# Точечные цели make
make test                 # Основной драйвер, PMF, ёмкость sysctl OID и surface-наборы
make test-security        # Политика NMTrust, CSPRNG, safe_fopen, Wave32 и защита дескрипторов
make check-wave18b        # Wave 18B multipass clear, диагностика SceneKit и FC hardening
make test-nullarc-ctl     # Изолированные fake-root тесты единого CLI операций
make test-item309-g2-stage3b  # Адаптер этапа 3B (только CPU)

# Ограниченный интеграционный тест фронтенда AIR (#269; рукописные фикстуры; без Mesa — только метаданные;
# полная компиляция фронтенда только при MESA_DIR/MESA_BUILD, указывающих на внешнее дерево Mesa)
nice -n 15 python3 -B tests/test_item312_air_frontend_integration.py

# Аудит приватности / PII по репозиторию и diff
python3 -B .github/scripts/privacy_audit.py
```

---

## Документация

| Категория | Основные руководства |
|---|---|
| **Установка и эксплуатация** | [Руководство по установке](docs/INSTALL.md) · [安装指南（中文）](docs/INSTALL_ZH.md) · [Проверяемый загрузчик (`scripts/install.sh`)](scripts/install.sh) · [Единый CLI (`nullarc-ctl`)](docs/NULLARC-CTL.md) · [OTA и обновления](docs/SEAMLESS-UPGRADE-AND-OTA.md) · [Контракт запуска v2](docs/V2-STARTUP.md) · [Процесс релиза](docs/RELEASE-PROCESS.md) |
| **Оборудование и совместимость** | [Список совместимости (HCL)](docs/HCL.md) · [Матрица совместимости приложений](docs/APP-COMPAT-MATRIX.md) · [Панель бенчмарков](docs/BENCHMARK-DASHBOARD.md) · [Известные проблемы](KNOWN_ISSUES.md) · [Ошибки](BUGS.md) |
| **Нативный Metal (G2 и Compute)** | [Конвейер нативного Render G2 3D](docs/NATIVE-RENDER-G2-3D-PIPELINE.md) · [Конвейер multi-pass RTT](docs/NATIVE-RENDER-MULTIPASS-PIPELINE.md) · [Интеграция Wave 18B](docs/wave18b-integration.md) · [Нативный Compute-бэкенд](docs/NATIVE-COMPUTE-BACKEND.md) · [P0 zero-copy](docs/NATIVE-COMPUTE-ZEROCOPY.md) · [P3 CP-DMA Blit](docs/NATIVE-COMPUTE-P3-BLIT.md) · [Этап 1 развязки G2](docs/item302-native-g2-dependency-stage1.md) · [Контракты Stage 3A](docs/item304-native-g2-backend-ops-stage3a.md) · [Адаптер Stage 3B](docs/item309-g2-stage3b-runtime-adapter.md) |
| **Stage 3 AIR → NIR → ACO** | [Graphics ABI v2](docs/STAGE3-AIR-NIR-GRAPHICS-ABI-V2.md) · [Графический фронтенд VS/PS](docs/STAGE3-AIR-NIR-GRAPHICS-VS-PS.md) · [Готовность FC Wave 18B](docs/wave18b-fc-readiness.md) · [Живой компилятор Phase 5C](docs/STAGE3-AIR-NIR-PHASE5C.md) · [Пилот декодирования AIR без LLVM](docs/item303-llvm-free-air-decode.md) · [Ограниченные тесты фронтенда AIR (#269)](docs/item312-air-frontend-integration.md) |
| **Ядро, безопасность и питание** | [Загрузка в ядре (без `phxdebug=1`)](docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md) · [Строгий AMFI и NMTrust](docs/ITEM48-SECURITY-AUDIT-AND-NMTRUST.md) · [Кольцевой лог PhxBringup и отказы](docs/ITEM268-PHXBRINGUP-LOGRING-AND-PT-REFUSAL.md) · [SMU 13.0.4 STAPM/STT и DYTC](docs/ITEM267-STAPM-CLIFF-AB-AND-PMF-FIX.md) · [Датчики SMCPhxSensor](docs/SMCPHX-SENSOR.md) |
| **Дисплей, VCN и AI** | [DCN 3.1.4 zero-copy](docs/BUILD36-DCN-ZC.md) · [Граница 10-bit SDR](docs/ITEM47-10BIT-HDR10-BOUNDARY.md) · [Динамический GPUVM VCN 4.0.2](docs/VCN-GPUVM-DYNAMIC-BO-DESIGN.md) · [Профили синхронизации приложений](docs/NVMTL-APP-PROFILES.md) · [Локальный AI Wave32](tools/ai/README.md) · [Зонды ray tracing](tools/rtprobe/README.md) |
| **Заметки к релизам** | [v0.14.0 (GitHub release notes)](https://github.com/AgnoyZ/nullarc/releases/tag/v0.14.0) · [v0.13.0](docs/RELEASE-v0.13.0.md) · [v0.12.0](docs/RELEASE-v0.12.0.md) · [v0.11.0](docs/RELEASE-v0.11.0.md) · [v0.10.0](docs/RELEASE-v0.10.0.md) · [v0.8.0](docs/RELEASE-v0.8.0.md) |

---

## Дорожная карта

Подробное отслеживание этапов — в [docs/roadmap.md](docs/roadmap.md).

| Горизонт | Фокус | Статус |
|---|---|---|
| **Native Metal 2M–2P** | Интерполяция цвета вершин (2M), автономная сборка (2N), примеры Apple AIR (2O) и оценка охвата системных `metallib` (2P). | В разработке |
| **Native Metal 3D–3G** | Жизненный цикл устройств и очередей (3D), владение ресурсами (3E), планирование команд (3F), синхронизация и отправка (3G). | В разработке |
| **Wave 19** | Нативный tiled 4x MSAA render и resolve (`SW_64KB_R_X/S_X/D_X`, `SQ_RSRC_IMG_2D_MSAA`). | 📋 Запланировано |
| **Питание и устойчивость** | Безопасная по умолчанию политика простоя GFXOFF / SDMA0 и дальнейшее укрепление изоляции зависаний GPU. | 📋 Запланировано |
| **Обобщение оборудования** | Запуск на других SKU RDNA 3 / RDNA 3.5 (`760M`, `740M`, `890M`, `RX 7000`). | 📋 Запланировано |
| **Отложено** | Внешние дисплеи (HDMI / USB-C DP, несколько экранов) и сон/пробуждение S0ix. | ⏸️ Отложено |

<details>
<summary><b>История релизов (<code>v0.4.0</code> → <code>v0.14.0</code> + <code>main</code>)</b></summary>

- **[`v0.14.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.14.0) (2026-12-26, тег `7de0bfa`, PR #267):** автономный релиз-установщик на сохранённой полезной нагрузке `v0.13.0` — в корне архива добавлены `./nullarc-ctl`, тонкий корневой `./install.sh` (`setup "$@"`, по умолчанию `--dry-run`), `tools/nullarc_ctl/*.py` включая `transaction.py` и `tools/security/gen-cdhash-manifest.py`; общий транзакционный `setup` с полной предварительной проверкой, проверкой образов доверия/AuxKC в staging, fsync-резервными копиями, автоматическим обратным откатом и командами восстановления; старые скрипты `install/` сохранены байт-в-байт. 68 записей манифеста (66 обычных + 2 симлинка); 56/56 записей нагрузки `v0.13.0` побайтно идентичны; SHA-256 архива `0c3578ad869c838ffc6f49b6e77824550783b955d7a770e2763cf6a1ba42c012`; проверка только офлайн (144 теста, включая 32 теста транзакций, воспроизводимость, приватность, безопасное распаковывание) — без проверки на железе и без заявлений о новых функциях драйвера.
- Предыдущие этапы охватывали контракты G2 (#260, #262, #266), владение буферами (#264), чтение AIR и фронтенд (#263, #265, #269), атомарную публикацию тестовых сборок (#268).
- **`main` · Native Metal** — Проверка команд рисования G2 (3C), строгая загрузка и кэширование AIR, тесты вычислительных и графических конвейеров и проверка треугольника на CPU. Независимый путь по умолчанию отключён. [#272](https://github.com/AgnoyZ/nullarc/pull/272) · [#276](https://github.com/AgnoyZ/nullarc/pull/276) · [#279](https://github.com/AgnoyZ/nullarc/pull/279) · [#280](https://github.com/AgnoyZ/nullarc/pull/280) · [#281](https://github.com/AgnoyZ/nullarc/pull/281) · [#282](https://github.com/AgnoyZ/nullarc/pull/282)
- **`main` после `v0.13.0` (Wave 18B, PR #233–#237, историческая приёмка `0bde7dfc`):** закрытие префикса очистки G0 в multipass, таблицы Set-0 текстур/сэмплеров на каждый draw, разреженное переотображение 32 слотов буферов SceneKit (устранён `vbuf_slot_oob`), бит-точный `fc_matrix` для нескольких типов, **10/10 нативной матрицы покрытия Wave 17 с 0 откатов на RADV**; только исторические доказательства на железе (для `v0.14.0` не перепроверялось).
- **[`v0.13.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.13.0) (Waves 15–18A, PR #205–#232):** multi-pass RTT в одном CB по умолчанию в G2, `135/135` нативных draw в реальных приложениях, смешанные Render+Blit CB, MTKView `8/8`, точность Wave 18A (`point_sprite_coord`, `vfmt_matrix`, `fc_true`), кольцевой лог 12 KiB в `PhxBringup 2B1E2E5B` + 9 sysctl SMU13 STT, `PhxCPPC 1.0.4` OEM DYTC, полный VRAM heap `4800 MiB` в RADV.
- **[`v0.12.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.12.0) (Waves 10–14E, PR #182–#204):** 60-кадровый нативный рендер + оконный present, 4-фазный `VMIDB_SHARED` E2E, покрытие G2 из 20 сцен, жизненный цикл `SurfaceShare` без утечек, Graphics ABI v2 (`libnullarc_air_nir.dylib`, 6 экспортов), `SMCPhxSensor 1.2.1` (26 ключей).
- **[`v0.8.0` – `v0.11.0`](https://github.com/AgnoyZ/nullarc/releases) (Waves 6–9A):** нативный Render G0 → G0.5 → G1 (2D-композитинг WindowServer) → G2 (3D-конвейер), динамический GPUVM BO VCN 4.0.2, укрепление сброса/устойчивости GFX11, перехват видео в браузере.
- **[`v0.5.0` – `v0.7.0`](https://github.com/AgnoyZ/nullarc/releases):** загрузка PSP/MES в ядре без `phxdebug=1`, минимальный SIP `0x803`, `SMCPhxSensor.kext`, нативный Compute P0 zero-copy и P1–P3, компилятор Stage 3 AIR → NIR → ACO, единый `tools/nullarc-ctl`.
- **[`v0.4.0`](https://github.com/AgnoyZ/nullarc/releases/tag/v0.4.0):** 120 Гц DCN 3.1.4 Layer-3 async zero-copy, аппаратный курсор BAR0 VRAM, 10-bit SDR, декодирование/кодирование VCN 4.0.2 VideoToolbox, строгий AMFI (`NMTrust.kext` + `NMTrustList.kext`).

</details>

<details>
<summary><b>Ранние исправления upstream (историческая справка)</b></summary>

- **IOSurface без копирования** — текстуры как линейные изображения прямо на страницах поверхности; загрузка CPU WindowServer 77 % → 36 %.
- **Кэш удержания поверхностей** — CoreAnimation каждый кадр заново оборачивает одни и те же IOSurface; удержание их импорта подняло перетаскивание окна с 64–69 до 116 к/с.
- **Пул видеопамяти** — непрерывная память под каждое выделение фрагментировалась за часы, и пробуждение экрана зависало; введён общий пул (в текущем baseline — UMA-пул 4 GiB).
- **Списки mutable-дескрипторов в RADV** — индексировались по отсортированному порядку биндингов вместо исходного; ломало размытия CoreImage и слоистые иконки Tahoe.
- **Развёртка вложенных циклов (Mesa 0006)** — новый вариант шейдера композитора компилировался в RADV ~2 с, по уровню цикла за круг оптимизаций; теперь ~1 с с тем же кодом.

</details>

---

## Название

**null + arc**: знак пустого множества (`∅`) драйвера, которого не существовало, чьё кольцо разомкнуто в дугу, соединяющую аппаратуру AMD RDNA 3 с Metal API от Apple. Подробнее в [гайде по бренду](assets/brand/README.md).

## Участие в разработке

Перед открытием pull request прочитайте **[AGENTS.md](AGENTS.md)**. Вклад должен сохранять зелёный офлайн-CI (`tools/nullarc_offline_ci.py`), проходить `.github/scripts/privacy_audit.py --diff origin/main` с нулём нарушений PII/закрытых символов и строго разделять офлайн-проверку и приёмку на реальном железе.

## Лицензии и благодарности

Для разных компонентов действуют разные лицензии; см. [LICENSE](LICENSE), [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) и [LICENSES/](LICENSES):

| Область | Лицензия |
|---|---|
| Оригинальный код nullarc (`src/phxbringup`, `src/nmtrust`, `src/smcphx`, `src/phxcppc`, `src/vcn`, `tools/phxctl`, `tools/installer`, `tools/nullarc_ctl`, `tools/stage3_air_nir_poc`, …) | **MIT** или **GPL-2.0-only** (на выбор) |
| Компоненты драйвера macOS, производные от NullMoth (`src/phxaccel`, `src/nmplugin`, `tools/nvmtl-patches`) | **PolyForm Noncommercial 1.0.0** (без коммерческого использования) |
| Патчи Mesa / RADV (`mesa-patches-phoenix`) | **MIT** |
| Предсобранные зависимости релиза (`libnvmtl_translate.dylib`, LLVM, прошивки AMD) | **LGPL-3.0**, Apache-2.0 с LLVM Exception и уведомления о прошивках AMD — см. [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) |

Проект ответвлён от **[luuumi-dev/nullarc](https://github.com/luuumi-dev/nullarc)** и построен на работе команды Linux `amdgpu`, **Mesa**, **NullMoth**, **[Cobalt64](https://cobalt64.com)**, **[Acidanthera](https://github.com/acidanthera)** и сообщества **AMD-OSX**.
