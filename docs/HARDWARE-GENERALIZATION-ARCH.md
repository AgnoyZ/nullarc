# NullArc Hardware Generalization Architecture (Item 126)

Status: **Phase 1 Complete (Offline C11 Foundation, Read-Only Probe & Codebase Audit)**.

This document records the complete codebase audit of ThinkBook 16 G6+ AHP / Radeon 780M (`gfx1103`) / fixed-UMA / CSOT panel / EC hardcoded assumptions, specifies the standalone Phase 1 generalization modules introduced in `src/common/` and `tools/nullarc_probe_hw.py`, and defines the phased integration roadmap for Phases 2 and 3.

> **Safety & Privacy Notice:** Phase 1 is 100% offline with zero live system mutations. All examples, PCI IDs, EDID vendor/product IDs, and memory offsets are generic or sanitized public hardware identifiers; no serial numbers, MACs, personal UUIDs, or host-private paths appear in this document or in code.

---

## 1. Phase 1 Architecture Overview

Phase 1 introduces three pure-C11, kernel+userspace portable modules under `src/common/` (zero external/libc dependencies, compatible with both C11 and C++17 kext/host compilation) plus an offline/read-only Python 3 probe tool:

| Component | Path | Purpose |
|---|---|---|
| Hardware Profile Registry | [`src/common/phx_hw_profiles.h`](../src/common/phx_hw_profiles.h), [`src/common/phx_hw_profiles.c`](../src/common/phx_hw_profiles.c) | PCI vendor/device + rev/CU lookup for RDNA 3 / RDNA 3.5 APUs and RX 7000 dGPUs, IP Discovery override merging, firmware prefix generation, fail-closed support tiers (`SUPPORTED`, `EXPERIMENTAL`, `PLANNED`, `UNSUPPORTED`). |
| Automatic VRAM / UMA Policy Planner | [`src/common/phx_vram_policy.h`](../src/common/phx_vram_policy.h), [`src/common/phx_vram_policy.c`](../src/common/phx_vram_policy.c) | Overflow-checked, non-overlapping memory layout planner across APU 256M/512M/1G/2G/4G+ BIOS carveouts and dGPU 8G–24G ReBAR layouts, with explicit small-BAR (256 MiB) dGPU detection and fail-closed rejection. |
| Table-Driven Machine & Display Quirks | [`src/common/phx_machine_quirks.h`](../src/common/phx_machine_quirks.h), [`src/common/phx_machine_quirks.c`](../src/common/phx_machine_quirks.c) | Isolates chassis/panel workarounds (ThinkBook 16 G6+ AHP 50 W EC STAPM cliff, `CPPC_MAX=160` / `CPPC_EPP=160`, CSOT `MNG007DA1-J` EDID `344x215 mm` fallback only when EDID reports `0x0`) from core drivers; defaults all other hosts to `NULLARC_QUIRK_GENERIC`. |
| Read-Only Probe & Config Generator | [`tools/nullarc_probe_hw.py`](../tools/nullarc_probe_hw.py) | Stdlib-only CLI supporting `--detect` (read-only macOS host probe), `--simulate` (offline matrix evaluation for any GPU/VRAM/RAM combo), and `--emit-startup-config` (generates schema-verified `expect_build: 36` configs while refusing writes to `/Users/Shared/phx-v2/startup/`). |

### Supported & Cataloged GPU Matrix (`src/common/phx_hw_profiles.c`)

| Family | PCI ID (`0x1002:...`) | Target | Type | GC / DCN / VCN / SMU IP | Support Tier |
|---|---|---|---|---|---|
| Phoenix1 (780M / 760M / 740M) | `0x15bf` | `gfx1103` | APU | `11.0.1` / `3.1.4` / `4.0.2` / `13.0.4` | `SUPPORTED` |
| Hawk Point (780M / 760M) | `0x1900` | `gfx1103` | APU | `11.0.1` / `3.1.4` / `4.0.2` / `13.0.4` | `SUPPORTED` |
| Phoenix2 / Little Phoenix (740M) | `0x15c8` | `gfx1103` | APU | `11.0.4` / `3.1.4` / `4.0.2` / `13.0.11` | `EXPERIMENTAL` |
| Hawk Point 2 (740M variant) | `0x1901` | `gfx1103` | APU | `11.0.4` / `3.1.4` / `4.0.2` / `13.0.11` | `EXPERIMENTAL` |
| Strix Point (890M / 880M) | `0x150e` | `gfx1150` | APU | `11.5.0` / `3.5.0` / `4.0.5` / `14.0.0` | `PLANNED` |
| Strix Halo (8060S / 8050S) | `0x1586` | `gfx1151` | APU | `11.5.1` / `3.5.1` / `4.0.5` / `14.0.0` | `PLANNED` |
| Krackan Point (860M / 840M) | `0x1114` | `gfx1152` | APU | `11.5.2` / `3.5.0` / `4.0.5` / `14.0.1` | `PLANNED` |
| Navi 31 (RX 7900 XTX/XT/GRE) | `0x744c` | `gfx1100` | dGPU | `11.0.0` / `3.2.0` / `4.0.0` / `13.0.0` | `PLANNED` |
| Navi 32 (RX 7800 XT / 7700 XT) | `0x747e` | `gfx1101` | dGPU | `11.0.3` / `3.2.0` / `4.0.0` / `13.0.10` | `PLANNED` |
| Navi 33 (RX 7600 / XT / M) | `0x7480` | `gfx1102` | dGPU | `11.0.2` / `3.2.1` / `4.0.4` / `13.0.7` | `PLANNED` |
| Any unknown vendor / device | `*` | — | — | — | `UNSUPPORTED` (fail-closed) |

---

## 2. Comprehensive Codebase Hardcoding Audit

Every ThinkBook 16 G6+ AHP, Radeon 780M (`gfx1103`), fixed-UMA/BAR0, display panel, and EC assumption across `src/` and `tools/` is cataloged below with exact `file:line` references.

### 2.1 PCI Vendor/Device IDs & `Info.plist` `IOPCIMatch`

| File & Line | Hardcoded Assumption | Impact / Generalization Action |
|---|---|---|
| `src/phxbringup/v2/Info.plist:32` | `IOPCIMatch` pinned to `0x19001002 0x15bf1002 0x15c81002 0x164e1002` | Missing `0x1901` (Hawk Point 2), Strix (`0x150e`/`0x1586`/`0x1114`), and Navi 3x (`0x744c`/`0x747e`/`0x7480`); includes Raphael `0x164e` (SMU 13.0.5, not supported by SMU 13.0.4 code). |
| `src/phxbringup/Info.plist:32` | Same 4-ID `IOPCIMatch` string (legacy v1 kext) | Keep legacy v1 untouched per invariants; gate v2 admission via `phx_hw_profile_lookup()`. |
| `src/phxaccel/Info.plist:35,45` | Same 4-ID `IOPCIMatch` on both `PhxAMDFB` and `NMXAccel` personalities | Extend in Phase 2/3 as each family achieves hardware verification. |
| `src/phxprobe/Info.plist:32` & `src/kext/Info.plist:32` | Same 4-ID `IOPCIMatch` | Align probe and driver matching with `phx_hw_profiles.h`. |
| `src/phxaccel/PhxHardwarePolicy.hpp:6-8` | `allowDevice()` hardcodes `darwinMajor == 25 && vendor == 0x1002 && device == 0x1900` | Rejects `0x15bf` (Phoenix1 780M/760M) and `0x15c8` (740M) on non-Hawk-Point hosts. Replace with `phx_hw_profile_is_admitted()`. |
| `src/phxbringup/core/ip/smu13.cpp:277-281` | Hardcoded PCI allowlist `0x15bf`, `0x15c8`, `0x1900` for SMU 13.0.4 | Does not distinguish `13.0.4` vs `13.0.11` (Phoenix2 `0x15c8` uses `MP1` base index 0, not 1) or dGPU SMU `13.0.0/13.0.7/13.0.10`. Replace with `profile.smu_ip` and `profile.smu_mbox_base_idx`. |
| `src/nmplugin/nvmtl_vk.c:2202-2207` | `NVMTL_PHOENIX_COLOR_GTT` checks `g_device_id != 0x1900` | Misses Phoenix1 `0x15bf` and Phoenix2 `0x15c8`. Replace with `profile.is_apu && profile.gfx_ip.major == 11`. |
| `src/kext/RDNA3Driver.cpp:30-31` & `src/kext/RDNA3UserClient.cpp:59` & `src/uapi/r3n_user_client.cpp:38` | Hardcodes `info.chip_id = 0x1900` instead of reporting live PCI device ID | Populate dynamically from matched PCI device ID. |
| `src/smcphx/SMCPhxSensor.cpp:103,240-301` & `src/smcphx/phx_smc_math.h:40,91` | Hardcodes Family `0x19` (Zen 3/4) and SMN root complex PCI `0x1022:0x14e8` | Strix Point / Zen 5 uses Family `0x1A` and a different SMN root bridge PCI ID. Needs Zen 5 CPU/SMN table in Phase 3. |
| `tools/phx_v2_startup.py:167-170,689` | `M2_TARGET_VENDOR = b"\x02\x10\x00\x00"`, `M2_TARGET_DEVICE = b"\x00\x19\x00\x00"` | Single-device `1002:1900` check breaks M2 takeover on `1002:15bf` / `1002:15c8` hosts. Parameterize via probe/profile table. |
| `tools/mesa_phoenix_identity.py:44,69` | Injects `device_id = 0x1900` and Firebat/Hawk Point subsystem ID into Mesa | Must read live PCI/topology identity rather than hardcoding `0x1900`. |
| `install/install.sh:59-60` | `grep -qE '"compatible" = <[^>]*"pci1002,(15bf|15c8|1900|1901)"'` | Should delegate hardware detection to `tools/nullarc_probe_hw.py --detect`. |

### 2.2 GPU Architecture, IP Versions, Firmware & Register Bases

| File & Line | Hardcoded Assumption | Impact / Generalization Action |
|---|---|---|
| `src/amd/phx_topology.h:65-113` | `phx_find_topology()` uses `subvendor == 0x103c && subdevice == 0x8c6a` for 760M, `0x15c8` for 740M, and defaults everything else (including `0x164e`) to 12-CU 780M | Incorrect CU/RB counts on non-HP 760M laptops and non-Phoenix GPUs. Replace with IP Discovery + `phx_hw_profile_apply_ip_discovery()`. |
| `src/amd/rdna3_chip_profile.cpp:10-33` | Static `kProfiles[]` only covers Phoenix1 (`11.0.1`/`13.0.4`) and Phoenix2 (`11.0.4`/`13.0.11`) and single `vcn_4_0_2.bin` | Extend via `phx_hw_profiles` for Navi 31/32/33 (`11.0.0`/`11.0.3`/`11.0.2`) and RDNA 3.5 (`11.5.x`). |
| `src/phxbringup/core/ip/fw_stage_bootstrap.cpp:11-29` & `tools/phxctl/bringup5.sh:27-46` | 17 hardcoded `gc_11_0_1_*.bin` / `sdma_6_0_1.bin` / `psp_13_0_4_toc.bin` file names, byte offsets, and sizes | Fails on Phoenix2 (`gc_11_0_4`, `psp_13_0_11`), Navi 3x (`gc_11_0_0/2/3`), and Strix (`gc_11_5_0`). Phase 2 must parse firmware headers dynamically using `profile.fw.*` prefixes (`src/amd/rdna3_fw_plan.h`). |
| `src/phxbringup/core/ip/mes11_bootstrap.cpp:13-15,435-456` | Hardcoded GC segment bases `SEG0=0x1260`, `SEG1=0xA000`, `SET_HW_RESOURCES` masks (`vmid_mask=0xff00`, `gc_base/mmhub_base/osssys_base`), and `kMesUcBase` | Segment bases differ on Phoenix2, Navi 3x, and Strix. Must populate from IP Discovery segment base table. |
| `src/phxbringup/core/ip/gfxoff.h:31-52` | Hardcoded GC 11.0.1 / RLC 4.1 absolute dword offsets (`0xEC43`, `0xEC78`, `0xA980`, `0x2004`, `0xF89A`) and `RLC_PG_DELAY_3 = 0x1388` | Segment-relative offsets must be computed from IP Discovery GC base addresses per family. |
| `src/phxbringup/PhxNativeABI.h:201-203` & `src/phxbringup/v2/PhxBringupService.cpp:1066-1082` | Hardcoded SMU13 MP1 BAR5 mailbox offsets `0x16282`, `0x16292`, `0x1629A` (`MP1 BASE_IDX 1`) | Phoenix2 (`SMU 13.0.11`) and dGPUs use `MP1 BASE_IDX 0` (different BAR5 offset). Compute from IP Discovery + `profile.smu_mbox_base_idx`. |
| `src/amd/phx_vcn40.h:21-22` & `src/vcn/phx_vcn_enc_session.cpp:584` & `src/vcn/phx_vcn_session.h:102` | Hardcoded VCN 4.0.2 segment bases `kSeg0=0x7800`, `kSeg1=0x7e00` and `RDECODE_AV1_VER_1` | Navi 31/32 (`VCN 4.0.0`), Navi 33 (`VCN 4.0.4`), and Strix (`VCN 4.0.5`) have different segment bases and multi-instance VCN (`VCN0`/`VCN1` on Navi 31/32). |
| `src/amd/phx_dcn_timing.h:90`, `src/amd/phx_dcn_i2c.h:26`, `src/phxaccel/accel/phx_drr_refresh.h:27`, `src/phxaccel/accel/phx_hidpi_scaler.h:54`, `src/phxaccel/accel/phx_panel_timing.h:23`, `src/phxaccel/accel/phxfb.cpp:346,2907` | Hardcoded DCN 3.1.4 DMU segment 2 base `0x34c0` (OTG0, DSCL0, PWRSEQ0 backlight PWM) | DCN 3.2.x (Navi 3x) and DCN 3.5.x (Strix) change DMU segment bases and register layouts; must derive from IP Discovery DMU bases and gate register writes by `profile.dcn_ip`. |
| `src/nmplugin/nvmtl_pm4_gfx11_render.c:707-708` | Hardcoded Phoenix `pc_lines = 1024 -> NUM_PC_LINES(255)` for `GE_PC_ALLOC` | Navi 31 (`4096`) and Navi 32 (`2048`) have larger parameter caches. Drive from `profile.pc_lines`. |
| `src/nmplugin/nvmtl_gfx1103_*.h` | Pre-extracted `gfx1103` ISA binaries embedded for native compute kernels | RDNA 3 (`gfx1100..1103`) shares ISA encoding, but `gfx115x` (RDNA 3.5) adds/changes instructions and requires per-target ISA selection or JIT compilation via Stage 3 AIR→NIR→ACO. |

### 2.3 Hardcoded UMA / BAR0 Aperture & VRAM Carveout Assumptions

| File & Line | Hardcoded Assumption | Impact / Generalization Action |
|---|---|---|
| `src/phxbringup/PhxUmaPool.h:13-17,103-109` | Hardcodes `kExpectedBar0Bytes = 256 MiB`, `kExpectedMcBase = 0x8000000000`, `kPilotWindowBytes = 64 MiB`, `kDefaultTopReserveBytes = 64 MiB`; refuses if `bar0Bytes != 256 MiB` or `mcBase != 0x8000000000` | Rejects ReBAR-enabled APUs (512M/1G/2G/4G BAR0), non-standard MC bases on Strix/dGPUs, and tight 512 MiB BIOS splits where 64 MiB pilot + 64 MiB top reserve leaves too little room. Replace with `phx_vram_plan_compute_ex()`. |
| `src/phxbringup/core/ip/fw_stage_bootstrap.cpp:51-56`, `src/phxbringup/core/ip/mes11_bootstrap.cpp:77-82`, `tools/phxctl/PhxUpstream34Layout.h:34-39` | Rejects any device where `mcBase != 0x8000000000` or `apertureBytes != 0x10000000` (256 MiB) | Breaks ReBAR APUs and all dGPUs (`apertureBytes >= 8 GiB`). Change equality `== 256 MiB` to `>= 256 MiB` and validate MC base alignment/48-bit bounds instead of pinning `0x8000000000`. |
| `src/phxbringup/core/mm/wired_budget.h:28-34` | Fixed `kDefaultCapMb = 6144`, `kVisTotal = 1024 MiB`, `kHiTotal = 3072 MiB`, `kGttCap = 2048 MiB` | Unsafe on 8 GiB / 16 GiB RAM systems (6 GiB wired cap causes kernel OOM pressure) and overly restrictive on 64 GiB+ hosts. Drive dynamically from `plan.wired_budget_cap_bytes` and `plan.gtt_cap_bytes`. |
| `src/phxbringup/v2/PhxBringupService.cpp:2245,2852-2854` & `src/phxbringup/core/vcn/vcn_arena.h:23-44` | Fixed `kVcnWindowsOff = 0x0C400000` and BAR0 fallback arena `0x0C600000` (58 MiB) or fixed 128 MiB/64 MiB UMA slice | On 512 MiB BIOS carveouts, allocating a 128 MiB static VCN arena starves GPUVM/textures. `phx_vram_policy` automatically selects `BAR0_58M_FALLBACK` + `vcn_gpuvm_preferred=true` on 512 MiB, `UMA_64M` on 1 GiB, and `UMA_128M` on ≥2 GiB. |
| `src/phxbringup/core/ip/smu13.cpp:38` & `src/phxbringup/v2/PhxDebugClient.cpp:16` | Fixed `kSmuTableVramOff = 0x1200000` | Must be validated against `plan.fw_rings` region bounds. |
| `src/phxaccel/accel/phx_dcn_cursor.h:39` & `src/phxaccel/accel/phxfb.cpp:864` | Hardcoded cursor BAR0 offset `0x00FC0000` (`[0x0FC0000, 0x0FE0000)`, 128 KiB) | Safe only when console FB fits below `0x0FC0000` (`<= 2560x1600x4`). On 4K/5K panels (`3840x2160x4 = 33.17 MiB > 15.6 MiB`), `0x00FC0000` collides with the boot console framebuffer! Phase 2 must place cursor dynamically above `console_fb.bytes`. |
| `src/phxaccel/accel/phx_hidpi_modes.h:186-206` | Static `kFirmwareRanges[]` table assumes 256 MiB BAR0 and fixed `[0x05000000, 0x08000000)` scaled aperture | Must be populated from `phx_vram_plan_t` so 256 MiB minimal splits omit scaled FB cleanly and 4K+ panels compute non-overlapping scanout offsets. |
| `src/phxaccel/accel/phxfb.cpp:646` | Fixed `kVramCap = 1024 MiB` | Under-reports VRAM on 2 GiB/4 GiB APUs and 8–24 GiB dGPUs. |
| `src/amd/rdna3_rebar_uma.h:14-16` | Hardcoded `kDefaultPhoenixVramBytes = 4 GiB`, `kDefaultDcnScanoutBytes = 64 MiB` | Superseded by `phx_vram_policy.h` multi-tier planner. |

### 2.4 ThinkBook 16 G6+ AHP Panel, Display & EC/Thermal Quirks

| File & Line | Hardcoded Assumption | Impact / Generalization Action |
|---|---|---|
| `src/kext/RDNA3Framebuffer.cpp:48-61` | Hardcoded synthetic EDID for `2560x1600 @ 120Hz` and `344 mm x 215 mm` | Must read real display EDID via I2C/AUX; only fall back via `phx_machine_quirk_resolve_panel_mm()`. |
| `src/phxaccel/accel/phx_dcn_handoff.h:31-38` | Hardcoded `kPanelRasterW = 2560`, `kPanelRasterH = 1600`, `kHidpiBackingW = 2880`, `kHidpiBackingH = 1800`, `kHidpiPitchBytes = 11520` | Rejects native HiDPI scaling on any non-2560x1600 display (1920x1080, 2880x1800, 3840x2160). Phase 2/3 must compute DML/DSCL plans from live OTG raster dimensions. |
| `src/phxaccel/accel/phx_hidpi_dml_panel.h:3-250` | Baked DML watermark/TTU tables exclusively for `2560x1600` (`htotal=2720, vtotal=1694, pixclk=552.9216 MHz`) | Gate this table strictly behind `PHX_QUIRK_FLAG_DML_2560X1600_120HZ` + matching live OTG timing; fall back to runtime DML/native-only scanout on other panels. |
| `src/phxaccel/accel/phxagdc.cpp:82-92` | Defaults `rasterW = 2560, rasterH = 1600` if `PhxFBWidth/Height` properties are absent | Derive fallback from boot framebuffer mode rather than `2560x1600`. |
| `src/uapi/r3n_user_client.cpp:161-162` | `if (in.width != 2560 || in.height != 1600)` validation gate | Replace with dynamic active raster bounds. |
| `src/amd/rdna3_dcn314_scanout.h:2,52` | Hardcoded `2560x1600 @ 120Hz` reduced-blanking eDP timing | Generalize via EDID DTD / CVT timing calculator. |
| `tools/display/gen_display_override.py:58-62` | Defaults to CSOT `0x0e6f:0x1615`, `344x215 mm`, `MNG007DA1-J` `0xFE -> 0xFC` EDID patch | Keep as explicit CLI flags; auto-detect panel vendor/product via `nullarc_probe_hw.py` and only apply CSOT quirk when `PHX_QUIRK_FLAG_PANEL_EDID_FE_NAME` is active. |
| `docs/SMU13-POWER-LEVELING.md:38-45,207-230` & `src/phxbringup/v2/PhxBringupService.cpp:2078` | ThinkBook 16 G6+ AHP `SSDT-DYTC` / EC 50 W STAPM cliff (unconstrained 5.1 GHz boost causes 64.6 W spikes, tripping EC down to 17–24 W / 545 MHz GFX; mitigated by `CPPC_MAX=160`, `CPPC_EPP=160`) | Encapsulated in `NULLARC_QUIRK_THINKBOOK_16_G6_PLUS_AHP` (`ec_stapm_cliff_watts=50`, `recommended_cppc_max=160`, `recommended_cppc_epp=160`). Generic hosts use `CPPC_MAX=-2`, `CPPC_EPP=128`, zero EC workarounds. |
| `tools/launchd/phx-power-tune.sh:40,105-114` & `tools/power/phx_gfxoff_soak.sh:191-193` | `phx_gfxoff_soak.sh` asserts `CPPC_EPP == 128` literally while ThinkBook thermal cliff tuning recommends `EPP=160` | Update soak guard in Phase 2 to check `CPPC_EPP >= quirk.min_safe_cppc_epp` (96) rather than hardcoding `== 128`. |

---

## 3. VRAM Carveout & Memory Policy Matrix (`src/common/phx_vram_policy.c`)

| Configuration | Tier | BAR0 | High-UMA | Pilot Window | VCN Arena Mode | VCN GPUVM Pref | Wired Budget Cap (32G / 64G RAM) |
|---|---|---|---|---|---|---|---|
| APU `< 256 MiB` | Fail-closed (`ERR_VRAM_TOO_SMALL`) | — | No | — | — | — | Refused |
| APU `256 MiB` | `APU_MINIMAL_256M` | 256 MiB | No | None | `BAR0_58M_FALLBACK` (≤56 MiB) | Yes | 3 GiB / 3 GiB |
| APU `512 MiB` | `APU_512M` | 256 MiB | Yes | 32 MiB | `BAR0_58M_FALLBACK` (58 MiB at `0x0C600000`) | Yes | 3 GiB / 3 GiB |
| APU `1 GiB` | `APU_1G` | 256 MiB | Yes | 64 MiB | `UMA_64M` (64 MiB high-UMA) | Yes | 4 GiB / 4 GiB |
| APU `2 GiB` | `APU_2G` | 256 MiB | Yes | 64 MiB | `UMA_128M` (128 MiB high-UMA) | No | 6 GiB / 12 GiB |
| APU `4 GiB+` | `APU_4G_PLUS` | 256 MiB | Yes | 64 MiB | `UMA_128M` (128 MiB high-UMA) | No | 6 GiB / 12 GiB |
| dGPU `8–24 GiB` + ReBAR | `DGPU_REBAR` | ≥ VRAM (or partial ≥ 512M) | No | None | `DEDICATED_128M` (at 256 MiB) | No | 8 GiB / 8 GiB |
| dGPU `8–24 GiB` + 256M BAR | `DGPU_SMALL_BAR` (`ERR_SMALL_BAR_DGPU`) | 256 MiB | No | — | — | — | Fail-closed (requires ReBAR) |

Every `PHX_VRAM_OK` plan is verified by `phx_vram_plan_verify_invariants()`:
1. All active regions are 4 KiB-aligned (`vcn_arena`, `pilot_window`, and `gpuvm_pool` are strictly 2 MiB-aligned).
2. No `offset + bytes` calculation overflows `uint64_t` or exceeds `total_vram_bytes`.
3. Every pair of active regions is strictly non-overlapping (`end_i <= offset_j || end_j <= offset_i`).

---

## 4. Phased Integration Roadmap (Phase 2 & Phase 3)

Phase 1 deliberately leaves `src/phxbringup/`, `src/phxaccel/`, `src/nmplugin/`, and `tools/nullarc_ctl/` untouched to guarantee zero merge conflict with parallel P0/P1 tracks.

### Phase 2 — Wiring into Existing Phoenix / Hawk Point Stack (`gfx1103`)

1. **PhxBringup v2 (`src/phxbringup/v2/` & `core/`)**:
   - Compile `src/common/phx_hw_profiles.c` and `src/common/phx_vram_policy.c` into `PhxBringup.kext` (keeping `kKextBuild = 36`).
   - On `PhxBringupService::start()`, query `phx_hw_profile_lookup()`, merge live IP Discovery data via `phx_hw_profile_apply_ip_discovery()`, and publish the resolved `phx_vram_plan_t` to `PhxUmaPool`, `WiredBudget`, and `vcn_arena`.
   - Lift the `apertureBytes == 0x10000000` and `mcBase == 0x8000000000` equality checks in `PhxUmaPool.h`, `fw_stage_bootstrap.cpp`, and `mes11_bootstrap.cpp` to use `phx_vram_plan_t` bounds.
   - Replace hardcoded `0x15bf`/`0x15c8`/`0x1900` SMU checks in `smu13.cpp` with `profile.smu_ip` and IP-Discovery-derived BAR5 mailbox offsets (`profile.smu_mbox_base_idx`).
   - Replace the 17-entry static `gc_11_0_1` firmware table in `fw_stage_bootstrap.cpp` with dynamic firmware header parsing keyed on `profile.fw.*` to unlock Phoenix2 (`0x15c8` / `gc_11_0_4`).
2. **PhxAccel (`src/phxaccel/`)**:
   - Replace `PhxHardwarePolicy.hpp::allowDevice()` single-ID `0x1900` gate with `phx_hw_profile_is_admitted()`.
   - Link `phx_machine_quirks.c` into `PhxAMDFB`: gate the baked `2560x1600@120` DML table (`phx_hidpi_dml_panel.h`) behind `PHX_QUIRK_FLAG_DML_2560X1600_120HZ` and resolve missing EDID mm exclusively via `phx_machine_quirk_resolve_panel_mm()`.
   - Compute hardware cursor VRAM placement dynamically above `console_fb` when panel resolution exceeds `2560x1600`.
3. **NVMTLDriver (`src/nmplugin/`)**:
   - Replace `g_device_id != 0x1900` checks in `nvmtl_vk.c` with `profile.is_apu`.
   - Parameterize `GE_PC_ALLOC` (`nvmtl_pm4_gfx11_render.c:707`) from `profile.pc_lines`.
4. **Startup & Power Tooling (`tools/`)**:
   - Generalize `M2_TARGET_DEVICE` in `tools/phx_v2_startup.py` to accept any `SUPPORTED` (or explicitly enabled `EXPERIMENTAL`) PCI ID from `phx_hw_profiles`.
   - Have `tools/phx-power-tune` consult `phx_machine_quirks` (or `tools/nullarc_probe_hw.py --detect`) so ThinkBook hosts get `CPPC_MAX=160` / `CPPC_EPP=160` while non-ThinkBook hosts default cleanly to `CPPC_MAX=-2` / `CPPC_EPP=128`.

### Phase 3 — Desktop RDNA 3 (RX 7000) & RDNA 3.5 (Strix Point / Halo / Krackan)

1. **Dynamic IP Discovery Segment Tables**:
   - Eliminate all static `SEG0=0x1260`, `DMU=0x34c0`, `VCN=0x7800/0x7e00` register bases across `PhxBringup`, `PhxAccel`, and `libphxvcnvt`; resolve every MMIO register from runtime IP Discovery segment tables.
2. **Desktop RDNA 3 (Navi 31 / 32 / 33)**:
   - Require Resizable BAR (`PHX_VRAM_TIER_DGPU_REBAR`) initially; add dedicated VRAM memory manager (no host-RAM UMA alias check), dGPU SMU 13.0.0/13.0.7/13.0.10 PM table parsers, and DCN 3.2.0/3.2.1 external DP/HDMI hotplug modesetting.
   - Support multi-instance VCN (`VCN 4.0.0` / `4.0.4`).
3. **RDNA 3.5 APUs (Strix Point `gfx1150`, Strix Halo `gfx1151`, Krackan `gfx1152`)**:
   - Add SMU 14.0.x mailbox protocol, PSP 14.0.x firmware loader, DCN 3.5.x display pipeline, VCN 4.0.5 codec definitions, and Zen 5 (Family `0x1A`) SMN support in `SMCPhxSensor`.
   - Update `IOPCIMatch` tables and promote profiles from `PLANNED` → `EXPERIMENTAL` → `SUPPORTED` only after isolated live-hardware verification per family.

---

## 5. Offline Verification

Run the strict C11 compile check, ASan+UBSan C unit test suite, and Python hardware probe matrix tests:

```sh
nice -n 15 make -j2 check-hw-gen-compile test-hw-gen
```

Read-only live host probe (zero system mutations, zero PII/serials):

```sh
python3 -B tools/nullarc_probe_hw.py --detect
python3 -B tools/nullarc_probe_hw.py --simulate --pci-id 0x15bf --vram-mib 512 --ram-gib 32
python3 -B tools/nullarc_probe_hw.py --simulate --pci-id 0x747e --vram-mib 16384 --ram-gib 64
python3 -B tools/nullarc_probe_hw.py --emit-startup-config --dry-run
```
