# NullArc v0.11.0 Release Notes (Wave 9A — W9-WS + W9-NATIVE + W9-GFXOFF)

> **Status: RELEASE-PREP — Stage S2 live hardware acceptance complete; NOT merged, NOT tagged, NOT published.**
> This document accompanies the release-prep PR branch `AgnoyZ/wave9b-v0.11.0-release-prep` based on
> `origin/main` `a354477c21d0f126b9c9dea84e55342c29593684` (PR #179, Wave 9A). Final `v0.11.0` PR merge,
> git tag creation, and GitHub Release publication remain **pending explicit owner sign-off**.
> Nothing in this document authorizes live EFI, AuxKC, NVRAM, SIP, AMFI, kext, or GPU/VCN
> mutations.
>
> All live-observed values below were recorded from the actual owner-approved Radeon 780M
> (`gfx1103`, macOS Tahoe 26 x86_64) Wave 9B Stage S2 post-reboot acceptance run
> (`2026-12-21 22:47–22:59 CST`) and the merged `main` Stage S1 offline verification; none were
> inferred from offline tests or fabricated. Offline gates and synthetic fixtures never
> authorize a hardware acceptance claim. Honest limitations and no-entry results are recorded
> verbatim in §2 and §5.

---

## 1. What Shipped in Wave 9A (PRs #178–#180)

`v0.11.0` rolls up the Wave 9A full-stack (PRs `#178`, `#179`, `#180`), all merged on
`origin/main` `a354477c21d0f126b9c9dea84e55342c29593684` and live-verified on the Radeon 780M
(`gfx1103`) with **all 7 fault counters + `debug.phx_vcn_gpuvm_faults` = 0** and
`nullarc_health_check.py --strict` **8/8 PASS**.

| PR | Lane | Scope |
|---|---|---|
| `#178` | **W9-WS (Item 226)** | Shared root backing per `(IOSurfaceID, plane)` across compatible `fbo` / `ropt` / sRGB-twin descriptor variants (Host Bo import + selector-23 export + `nvk_image` generation); fail-closed compatibility (dimensions, pitch/alloc, pixel format, element size, non-sRGB-twin format, ShaderWrite on non-storage root get a dedicated root). `_vramOn` roots are weakly cached/shared (never pinned by the keep table). `nvmtl_surface_keep_size` adds `_retiredBackings` to every root's byte budget so in-place epoch upgrades cannot undercount wired memory. Device monitor now covers only cache/keep/root-map critical sections; alias/view creation and root/alias imports run outside it. `nvmtl_ss_epoch()` is lock-free (atomic) with cached binding-table generation so per-draw ensure/resync probes avoid `g_ss_lock`. Kill switch `NVMTL_WS_SHARE_ROOT_BACKING=0` (or `NVMTL_WS_HOTPATH_OPT=0`) restores per-variant roots. |
| `#179` | **W9-NATIVE (Item 227)** | Opt-in `NVMTL_RENDER_G2_AIR_NIR=1` (exact `"1"`, default OFF) routes Native Render G2 VS/PS through `libnullarc_air_nir.dylib` Graphics ABI v2, bypassing the injectable test hook and failing closed to RADV on any unsupported VS/PS feature, missing binding, or non-v2 ABI. Enforces all five GFX11 NGG-VS/PS invariants (`s[0:1]` ring_offsets, `SPI_PS_INPUT_ENA/ADDR`, `GE_PC_ALLOC`, split PWS + 64-bit fence, `SPI_BARYC_CNTL`/DB parity) plus the fixed USER_DATA binding layout, with `g2_air_nir_{attempts,hits,fallbacks}` telemetry. Structured `shadow-diff[g2]` sink: keeps `shadow-diff[` lines in release syslog, emits canonical `shadow-diff[g2]: status=...` through a no-sink stderr default, mirrors the plugin sink to stderr. Pure headless-vs-windowed `CAMetalLayer` present contract (`present_headless_rejects`; headless is never native-eligible). Dylib ABI unchanged (exact 6 exports / 3 `/usr/lib` deps). |
| `#180` | **W9-GFXOFF (Item 228)** | Pure SMU13 `ThrottlerStatus` diagnostics (`core/ip/throttler_diag.h`): `mask_seen`, `EDC_GFX` count/consec/max_consec, hard-bit count; classify isolated transient `EDC_GFX` vs sustained/hard bits (thermal/TDC/VR/PROCHOT/`EDC_CPU`/reserved always hard). `PhxBringup` v2 publishes **5 read-only additive OIDs** (`debug.phx_pm_throttler_mask_seen`, `debug.phx_pm_edc_gfx_{count,consec,max_consec}`, `debug.phx_pm_throttler_hard_count`), taking registered demand to **139/256** (117 free) with `kKextBuild=36` unchanged. `phx_gfxoff_soak.sh` keeps strict default and adds bounded opt-in `--allow-transient-edc-gfx[=N]` (N≤10), `--baseline-sec` idle-power A/B report, throttler bit histogram, and reads actual build-36 `debug.phx_gfxoff_sdma_*` + ioreg `phx-sdma0-halted` keys (no nonexistent `debug.phx_sdma6_*`). Read-only `tools/bench/p12_sdma6_gfxoff_soak.py` builds the A/B report and performs `--check-keys`. |

---

## 2. Verified 780M Live Stack (`0` GPU / Display / VCN Faults)

Verified on **ThinkBook 16 G6+ AHP** (AMD Ryzen 7 8845H, Radeon 780M / RDNA 3 `gfx1103`,
2560×1600 120 Hz eDP, macOS 26 x86_64), strict AMFI via `NMTrust.kext` +
`NMTrustList.kext`, SIP `0x803`, zero-`phxdebug=1` in-kernel boot. Stage S2 report:
`/Users/Shared/nullarc-wave9-stage-20261221/STAGE-S2-ACCEPTANCE-REPORT.md`
(`2026-12-21 22:47–22:59 CST`; fresh post-reboot boot time `22:42:36`; rollback backup intact at
`/private/var/db/nullarc-wave9-20261221/rollback-wave9.sh`).

### 2.1 Gate 1 — Boot / AMFI / Trust / Identity / Health Check (`PASS`)

- **Kernel (`PhxBringup.kext`):** UUID **`3D16E706-5862-353A-A7DF-1F43353C160E`**, CDHash
  `4da3c2f5084a3679e49dd2691d0409754781272b`, `phx-build=36` (`kKextBuild=36` invariant
  preserved), `phx-boot-state=2`, `phx-startup=31`, `phx-debug=No`, `phx-vcn-fw=True`,
  `phx-sdma0-halted=18446744073709551615` (`-1`, halted default before opt-in unhalt).
- **Sysctl inventory:** **139/256 OIDs live**, including the 7 PM power-limit/STAPM rows, all
  5 new W9-GFXOFF SMU13 throttler OIDs (plus existing `debug.phx_pm_throttler`), all 5
  `debug.phx_wait_timeout_last_*` rows, and `debug.phx_vcn_gpuvm=1`.
- **User-space identity:** `NVMTLDriver` UUID **`C5AD9EDF-097D-3945-BDED-3E871DDD7246`**,
  CDHash **`211e669ace1875cad38bf051d69f9ada19a92460`**; `libnullarc_air_nir.dylib` UUID
  `CD31CFEF` (`nullarc_air_nir_graphics_abi_version() == 2`); `nvrm610.conf` inode `7384478`
  (both paths, 9 knobs, Wave32 compute interlock intact); `app-profiles.conf` inode `14954851`
  (3 profiles / 19 rules).
- **AMFI / SIP / Trust / AuxKC:** SIP `0x803`; `boot-args` contains zero `phxdebug=1`;
  `debug.nmtrust_hashes=9`, `debug.nmtrust_elsewhere=0`, `debug.nmtrust_routed=2`,
  `debug.nmtrust_allowed=280`; AuxKC exact **5 bundle IDs** (`AppleMobileDevice`,
  `HighPointIOP`, `HighPointRR`, `PhxAccel`, `NMTrustList`); 9-CDHash `NMTrustList.kext`.
- **Health / faults:** `tools/nullarc_health_check.py --strict` **8/8 PASS (0 WARN, 0 FAIL)**
  both pre-soak and post-soak; **all 7 fault counters + `debug.phx_vcn_gpuvm_faults` = 0**;
  zero panics/hangs/resets; `WindowServer` PID **`204`** stable across all 4 gates.

### 2.2 Gate 2 — W9-WS IOSurface Root Sharing, `_vramOn` Cache & Lock Opt (`PASS`)

- **Live log:** `NVMTL: surface root sharing: ON (hotpath=1, NVMTL_WS_SHARE_ROOT_BACKING=unset)`
  confirmed across `WindowServer`, `NotificationCenter`, `WebKit.GPU`, `VTDecoderXPCService`,
  and probes.
- **15 s live memory/reference telemetry (`logs/gate2-ws-15s.log`):**
  - `debug.phx_mem_ref_host`: **`0`** across 15/15 samples (flat zero).
  - `debug.phx_mem_ref_cap`: **`0`** across 15/15 samples (flat zero).
  - `debug.phx_mem_bytes`: **`819–866 MiB`** (post-check `820.7 MiB`, bounded; Wave 8B leak
    was `5.46 GiB`).
- **Two 4 s `WindowServer` samples (`PID 204`):**
  - Sample 1 (`logs/ws-sample-wave9b.txt`, 22:48 CST): `CGXUpdateDisplay = 1021`,
    `newTextureWithDescriptor:iosurface:plane: = 219` (21.4%), `waitUntilScheduled = 31/1021`
    (**3.0%**), `nvmtl_vk_image_write = 0`, `nvmtl_vk_image_destroy = 0`, `nvmtlSurfaceIn = 1`.
  - Sample 2 (`logs/ws-sample-wave9b-2.txt`, 22:51 CST): `CGXUpdateDisplay = 908`,
    `nvmtlNewSurfaceTexture = 170` (18.7%), **`nvmtl_surface_make_alias = 1`** (live
    cross-fbo/ropt alias sharing confirmed), `waitUntilScheduled = 31/908` (**3.4%**),
    `nvmtl_vk_image_write = 0`, `nvmtl_vk_image_destroy = 0`; `WindowServer` CPU `35.1%` /
    RSS `573 MiB` while `Orca Helper` was actively rendering at `51.4%` CPU.
- **Honest active-workload note:** active Orca desktop rendering caused ~35% `WindowServer` CPU
  with new unique IOSurface allocations (`nvmtl_surface_make_root`), which is normal active
  compositing churn rather than a leak (`phx_mem_bytes` stayed bounded at ~821 MiB).

### 2.3 Gate 3 — W9-NATIVE AIR→NIR G2 Bridge, `shadow-diff[g2]` Sink & Present Contract (`PASS` Functional / Fail-Closed)

All probes ran against live `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle`
(`C5AD9EDF`), with **0 fault deltas**:

| Run | Mode / Env | Result | Pixels Exact | Elapsed | Fault Delta | Log |
|---|---|---|---|---:|---:|---|
| 3A | G2 Control (RADV default) | **11/11 PASS** | `4096/4096` all scenes | `395.578 ms` | `0` | `logs/gate3-g2-control.log` |
| 3B | G2 Opt-in (`NVMTL_RENDER_G2=1 NVMTL_RENDER_SHADOW_DIFF=1`) | **11/11 PASS** | `4096/4096` all scenes | `417.839 ms` | `0` | `logs/gate3-g2-shadowdiff.log` |
| 3C | G2 AIR→NIR (`NVMTL_RENDER_G2=1 NVMTL_RENDER_G2_AIR_NIR=1 NVMTL_RENDER_SHADOW_DIFF=1`) | **11/11 PASS** | `4096/4096` all scenes | `422.634–435.619 ms` | `0` | `logs/gate3-g2-airnir.log`, `gate3-g2-airnir-stderr.log` |
| 3C+ | G2 AIR→NIR + `NVMTL_AIR_GRAPHICS_COMPILER=nir` | **11/11 PASS** | `4096/4096` all scenes | `416.883 ms` | `0` | `logs/gate3-g2-airnir-full.log` |
| 3D | Present Control (RADV default) | **PASS (`state=ok`)** | `4096/4096` | `389.527 ms` | `0` | `logs/gate3-present-control.log` |
| 3E | Present Opt-in (`NVMTL_RENDER_BACKEND=native NVMTL_RENDER_G2=1 NVMTL_RENDER_PRESENT=1 NVMTL_RENDER_SHADOW_DIFF=1`) | **PASS (`state=ok`)** | `4096/4096` | `366.635 ms` | `0` | `logs/gate3-present-native-optin.log` |

All live probe runs (G2 control, G2 opt-in, G2 AIR→NIR including the explicit NIR-env run,
present control, present opt-in) passed **11/11 checks / `4096/4096` exact pixels / 0 faults**.

- **Real AIR→NIR Graphics ABI v2 execution confirmed:** live `libnullarc_air_nir.dylib`
  (`CD31CFEF`, `graphics_abi_version == 2`) was invoked by `NVMTL_RENDER_G2_AIR_NIR=1` and wrote
  4 fresh `.nmisa` cache entries in the user AIR→NIR ISA cache (`1768 B`, `1868 B`, `2628 B`,
  `3240 B`) at `22:53–22:54`, explaining the `vbo_triangle` cold-compile latency jump
  (`1.492 ms` control → `15.478 ms` cold AIR→NIR → `4.535 ms` warm cache).
- **Honest runtime finding (G2 shadow-diff line not emitted live):** although `NVMTLDriver`
  confirmed `native render G2: opt-in process confirmed (NVMTL_RENDER_G2=1)` and opened the
  VMID 8 native runtime + VMID-B zero-copy buffers, `nvmtl_vk_native_render_g2_shadow_diff_start()`
  did not submit a live G2 shadow pass on this host and **fell back fail-closed to RADV** (no
  `shadow-diff[g2]: status=exact` line was emitted on stdout/stderr or syslog; 0 faults,
  4096/4096 exact pixels). Follow-up diagnostic logging on the exact `g2_runtime` refusal mask
  bit is recommended for Wave 10.
- **Honest runtime finding (native present opt-in fallback):** `metal_native_present_probe`
  with full opt-in logged
  `native present: opt-in active but drawable descriptor unavailable (sid=245 va=0x0 pitch=256 len=16384 cookie=0); RADV present fallback`
  (`phx surf-share: surface 245 export refused (-2/2)`), honoring the fail-closed zero-corruption
  contract.

### 2.4 Gate 4 — W9-GFXOFF Controlled `CPPC_EPP=160` A/B Soak (`PARTIAL / HONEST NO-ENTRY`, Safety `PASS`)

- **Key probe (`p12_sdma6_gfxoff_soak.py --check-keys`):** **PASS** (`missing_sysctl: []`,
  `missing_ioreg: []`); all 5 new SMU13 throttler OIDs + build-36 SDMA/GFXOFF keys verified live.
- **SDMA0 unhalt (`debug.phx_gfxoff_sdma_unhalt=1`):** **PASS** — `debug.phx_gfxoff_sdma_ok=1`,
  ioreg `phx-sdma0-halted=0`, `sdma_f32=134758400`, `sdma_cntl=268444736`,
  `sdma_cgcg=4194306`, `sdma_status=1189014871`, `sdma_rb_cntl=264192`, `gfxoff_errors=0`.
- **Soak command:**
  `phx_gfxoff_soak.sh --live --baseline-sec 20 --duration 30 --sample-sec 2 --idle-ms 500 --allow-transient-edc-gfx=2`
  (`logs/gfxoff-ab-wave9b/soak.csv`, 18 samples = 7 baseline + 11 soak;
  `logs/gfxoff-ab-wave9b/summary.json`, `logs/ab-report-wave9b.json`).
- **Safety / completion:** `exit_code=0`, `abort_reason=""`,
  `windowserver_pid_stable=true` (`204`), `sdma_ok_last=1`, `gfxoff.errors_max=0`; all 7 fault
  counters + `debug.phx_vcn_gpuvm_faults` = 0; post-soak `debug.phx_gfxoff=0`,
  `debug.phx_gfxoff_state=0` restored.
- **Power A/B telemetry (active desktop, not true idle):**
  - Baseline (7 samples, GFXOFF=0): `socket_mw=19740.1`, `apu_mw=17361.9`,
    `vdd_mw=15767.9`, `busy=26.0%`, `gfx_temp=35.5 °C`, `soc_temp=36.7 °C`.
  - Soak (11 samples, GFXOFF=1 armed): `socket_mw=16489.9` (`-3250.2 mW`),
    `apu_mw=14557.9` (`-2803.9 mW`), `vdd_mw=13344.9` (`-2422.9 mW`), `busy=26.5%`,
    `gfx_temp=35.0 °C`, `soc_temp=36.3 °C`.
  - **Honest note:** because `entries_delta == 0`, this power delta reflects normal host workload
    fluctuation rather than GFXOFF parking savings.
- **Honest `pass=false` reasons (2 real live-host findings):**
  1. **`gfxoff.entries_delta == 0` (`state_last=1` = Armed, never entered `2` = Parked):**
     active desktop/agent workload kept `busy=22–30%` (avg `26.5%`) and `zc_flips_delta=2403`
     (~48 flips/s), preventing a continuous `500 ms` GPU idle gap required for GFXOFF entry. A
     true quiet-desktop idle test (no active UI animations / agent builds) is required to
     measure real GFXOFF entry and idle power savings.
  2. **`throttler.ok == false` (`kernel_edc_gfx_max_consec = 4 > max_edc_gfx_consec = 2`):**
     CSV samples saw only 2 isolated `EDC_GFX` (`4096`) hits (`max_consecutive_edc_gfx_csv=1 <= 2`,
     `mask_histogram={"0":10,"1":6,"4096":2}`, `hard_bit_samples=0`), but the higher-rate kernel
     PM tick counter `debug.phx_pm_edc_gfx_max_consec` reached **`4`** (`edc_gfx_count: 9 -> 54`)
     during active desktop/CPU load, while `debug.phx_pm_throttler_hard_count` stayed flat at `2`
     (0 hard deltas during soak) and temperatures stayed `33.1–38.8 °C` (0 hard bits).
  3. **Secondary observation:** `debug.phx_pm_stapm_cur_mw` fluctuated `4–50 W` during
     idle/burst intervals on AC power (`stapm_opn_mw=54`, `pm_target=50`, `cppc_epp=160`);
     `phx_gfxoff_soak.sh`'s preflight `< 25 W` guard can trip transiently if sampled on a
     low-wattage tick.
- **Default-OFF preserved:** `PHX_GFXOFF=0` / `PHX_SDMA_UNHALT=0` remain default-OFF.

### 2.5 Merged `main` Offline CI

- `nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2` on merged `main` `a354477c`:
  **54 PASS / 0 FAIL / 0 TIMEOUT / 0 SKIPPED** (`logs/offline-ci.log`, 547.98 s).
- `python3 -B .github/scripts/privacy_audit.py` on merged `main`: **0 violations** across
  **1853** tracked files (`logs/privacy-audit.log`).

---

## 3. Live-Verified Binary Identities (`v0.11.0` Package)

| Component | Mach-O UUID | CDHash (20B SHA-256) | Notes |
|---|---|---|---|
| `NVMTLDriver.bundle` `NVMTLDriver` | `C5AD9EDF-097D-3945-BDED-3E871DDD7246` | `211e669ace1875cad38bf051d69f9ada19a92460` | Wave 9A W9-WS shared root backing / `_retiredBackings` / lock scope + W9-NATIVE AIR→NIR G2 bridge, `shadow-diff[g2]` sink & present contract; 2,661,424 B; SHA-256 `dd3da39941b57f930c87a6a8e113b28d3cad7eaae09067aca22207f5538efc0f` |
| `libnullarc_air_nir.dylib` | `CD31CFEF-E4FE-3B14-BF03-38EB92DBB025` | `52d75c9833b326e1046b7553e83159b5bb13c094` | Unchanged live; Graphics ABI v2, exact 6 exports / 3 `/usr/lib` deps; SHA-256 `24fb73952ec6126ab2c94487a2969a1dfe8451852da4341ee88d6a36b66dea13` |
| `libnvmtl_translate.dylib` | `0B6419BA-D4DF-314D-8DEF-76353CA75FCA` | `931f1cfe65e080cc0e168db409ae659f97db40b7` | Unchanged live; 19-export B-36 ABI; SHA-256 `620d20749a296be50e2481cc10e62b24197798ed9c6d1a5cfcc6d8e5f6803181` |
| `libphxvcnvt.dylib` / `libnmxvt.dylib` / `libnvencvt.dylib` | `23C46695-70CB-3B71-8FE5-B2B5465F5C1B` | `e29a90fe7135528213861a4d5a4f3eb6e76a23e4` | Unchanged live; same signed bytes (3 images → 1 CDHash); 18 exports; SHA-256 `6a0add619f563c4cfb8df8448fa690e5026b98c44f27203e3dd05ab1fac81a82` |
| `air-runtime/libLLVM.dylib` | `5A4BA5B9-8C96-3773-AEF4-E91B8AC7A708` | `cc6e91c737330392ed8e5c111495866d2b4975c4` | Unchanged live; SHA-256 `c8f4db33ebf63a2e691690435b4a8bf470c0f307b10a09a0c8c58930f0dc499d` |
| `air-runtime/libzstd.1.dylib` | `A349ACD6-7693-3C78-B0E9-5B6950599D4F` | `eb0b2195688537171afec10e8442b0beca54f516` | Unchanged live; SHA-256 `261ca1b875b5f4bbc6b01d405cabc61d9ad9988f0aaab59e420f5b14ec94a0e3` |
| `libvulkan.1.4.362.dylib` | `FD3F9488-8D71-3BF6-83D9-D08A42E1A601` | `76382ae84de9b3f51308d889e47f38c6d50ede2f` | Unchanged live; SHA-256 `dc81d04917bd1aad88b2ec150ff3150f44dd24b786b227874492aae62e7c9c6e` |
| `libvulkan_radeon.dylib` | `CA6BCA4B-CA86-3416-B696-9283FE158C6C` | `8b3c737ffbab111c3f9c95ba81c14a5f0c985219` | Unchanged live; SHA-256 `4725e09eb36657ac9494e4d51f33993ca3ebb94c454b5cfa22fa6f7328f2b7ef` |
| `PhxVcnVideoDecoder.bundle` binary | `65EF6591-E6A4-34AD-85DD-211F13359EE2` | `ed3251db5b7808d59254887acfb0166a6d5e67c0` | Unchanged live; exact 5-codec default (`avc1`, `avc3`, `hvc1`, `hev1`, `av01`), 0 DRM, no `vp09`; SHA-256 `342c08bd6b8d915899fbf36eaeea11a0027d1b471c62a038286974a66a42db63` |
| `PhxBringup.kext` binary | `3D16E706-5862-353A-A7DF-1F43353C160E` | `4da3c2f5084a3679e49dd2691d0409754781272b` | Wave 9A `kKextBuild=36`, `oids[256]`, **139/256 OIDs live** incl. 5 SMU13 throttler diagnostics; SHA-256 `45ece1382692e0cded391ada41418536f3b1a0ff1170ca948ab2ade004606ed0` |
| `PhxAccel.kext` binary | `F7775D61-CFF7-3610-B018-D196DB13732B` | `601a2436e64d941d75303d7348a28db6517be116` | Unchanged live; SHA-256 `9682888f61749dc7875c8fa5491f2001cba64f20c619f46a3d854a70d63cc3a4` |
| `SMCPhxSensor.kext` binary | `5425B172-CAFB-32D7-846C-59A060F2F3CF` | `449d1c87e68562060f30c8b8c2b4d54abed1695a` | Unchanged live; 11 SMC keys; SHA-256 `e74f5b290fbef558a1a76a9018e6f5765d9999d9b39df44b495b1844a5760ec3` |
| `NMTrust.kext` binary | `E5E800F4-1D9D-3636-95B5-68C2C8EA5672` | `6f22d134bc08eac32e8aee1b26fa7c7264693cb4` | Unchanged live; SHA-256 `25616cb63c24c60fd3c5670db77d679acf7317160f71401c05f03c2620683c9b` |
| `NMTrustList.kext` | bundle CDHash `f11727285aa1599e5ba9dccab610c594efeb90f0` | **9 unique CDHashes across 11 trust images** | Regenerated for `C5AD9EDF`; `Info.plist` SHA-256 `6a5a8e737ebdff0346c0a37347ee66fdb35437a1e5a7fd08eae3a1334bb422ce`; `debug.nmtrust_hashes=9`, `elsewhere=0` |
| `PhxCPPC.kext` (live baseline) | `C21B84A9-8BBA-3D35-95DD-92322FE3D8CD` | `60d68e36feb86fa9890178d37ea0a11866375b5b` | Unchanged live; not rebuilt |

**`NMTrustList.kext` 9 unique CDHashes (11 trust images, 0 stale / missing / duplicate):**

| # | CDHash (20B) | Trust image |
|---|---|---|
| 1 | `211e669ace1875cad38bf051d69f9ada19a92460` | `NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` (changed: `C5AD9EDF`) |
| 2 | `931f1cfe65e080cc0e168db409ae659f97db40b7` | `NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib` |
| 3 | `e29a90fe7135528213861a4d5a4f3eb6e76a23e4` | `libnmxvt.dylib` = `libnvencvt.dylib` = `nvmtl/libphxvcnvt.dylib` |
| 4 | `cc6e91c737330392ed8e5c111495866d2b4975c4` | `NVMTLDriver.bundle/Contents/MacOS/air-runtime/libLLVM.dylib` |
| 5 | `eb0b2195688537171afec10e8442b0beca54f516` | `NVMTLDriver.bundle/Contents/MacOS/air-runtime/libzstd.1.dylib` |
| 6 | `76382ae84de9b3f51308d889e47f38c6d50ede2f` | `nvmtl/libvulkan.1.4.362.dylib` |
| 7 | `8b3c737ffbab111c3f9c95ba81c14a5f0c985219` | `nvmtl/libvulkan_radeon.dylib` |
| 8 | `52d75c9833b326e1046b7553e83159b5bb13c094` | `nvmtl/libnullarc_air_nir.dylib` (`CD31CFEF`) |
| 9 | `ed3251db5b7808d59254887acfb0166a6d5e67c0` | `PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder` |

**Other live baseline identities:** `phx_boot_bringup` UUID
`EA9EDA32-0D36-3558-B228-C782A77FAE91` (release stage copy ad-hoc signed: CDHash
`aa312776f9ff1ba054640d243a25d7ee988a49af`, SHA-256
`cba9c46f8e992dcbaefee3671ad543507f6b8a6da4132880b85df9a5f2b9bdc9`); `SSDT-DYTC-50W.aml`
SHA-256 `c689f091632e11cf307a81565b165a190eab45f7a85b9c8c85fc42dd75282d05` (425 B);
`phx-vcn.sh` SHA-256 `98a229c4318f149534fd0d98b97fac7891e1ad11f4a85616a9f3007686e6e52c`
(20,394 B, `/usr/sbin/ioreg` + quote strip); `nvrm610.conf` SHA-256
`e4b8ce8c11b3df264d7850eb127b12157c6e5c9a79684546728fa07452e8c23f`;
`app-profiles.conf` SHA-256 `a624cce8b8f8adcabdf1576973c3d3d510660ce5a7314ee035678648d45174b8`.

---

## 4. Release Archive & Pre-Flight

The real `v0.11.0` archive is assembled outside the repository in
`/Users/Shared/nullarc-wave9-stage-20261221/release-v0.11.0/` (`stage/`, `dist/`) and packaged
with `tools/build_release_bundle.py --version v0.11.0 --stage-dir .../stage --out-dir .../dist`
(the bundler maps `v0.9.0+` tags to its `v0.9.0` gate profile, which enforces the Wave 7
source/doc invariants in addition to every Wave 6 / `v0.8.0` gate: `kKextBuild=36`, 4-token
PCI ID match, exact 9-CDHash `NMTrustList.kext` parity, exact 6-export / 3-system-lib
`libnullarc_air_nir.dylib`, 18-export `libphxvcnvt.dylib`, strict 5-codec default video
bundle, optional 19-export translator ABI, ACPI SSDT checksum, recovery/install checks, and
privacy audit).

The stage tree matches the `v0.10.0` archive layout and is populated with the Wave 9B staged
`PhxBringup.kext` (`3D16E706`), `NVMTLDriver.bundle` (`C5AD9EDF`), and 9-CDHash
`NMTrustList.kext` (`f1172728`), plus the unchanged live `libnullarc_air_nir.dylib`
(`CD31CFEF`), `libvulkan_radeon.dylib` (`CA6BCA4B`), `PhxVcnVideoDecoder.bundle` (`65EF6591`),
and the remaining signed kexts / support files from the same verified sources as `v0.10.0`.
No binaries or tarballs are committed to git.

Exact archive byte size, SHA-256, manifest counts, `codesign` results, and round-trip
verification are recorded in the external pre-flight report
`/Users/Shared/nullarc-wave9-stage-20261221/release-v0.11.0/V0.11.0-RELEASE-PREFLIGHT.md`;
release artifacts stay outside the repository and nothing is tagged or published.

---

## 5. Known Limitations, Deferred Items & Honest Boundaries

### 5.1 Headless `CAMetalLayer` present fallback (`va=0x0 cookie=0`)
Gate 3E passed (`present_requests=1`, pixels exact `4096/4096`, `state=ok`), but the *native*
`objc.present` path defers to the RADV present fallback because the headless `CAMetalLayer`
exposes no WindowServer drawable descriptor
(`sid=245 va=0x0 pitch=256 len=16384 cookie=0`; `phx surf-share: surface 245 export refused (-2/2)`).
The W9-NATIVE offline headless-vs-windowed contract (`present_headless_rejects`; headless is
never native-eligible) is enforced; a live **windowed** WindowServer drawable present test
remains a Wave 10 item.

### 5.2 G2 `shadow-diff[g2]` live line not emitted (fail-closed RADV fallback)
The W9-NATIVE bridge, canonical sink, release log filter, and stderr mirror are landed and
offline-covered, and live `libnullarc_air_nir.dylib` Graphics ABI v2 compilation/caching was
observed (4 `.nmisa` entries). However, on this live host the G2 capture fell back fail-closed
to RADV and no literal `shadow-diff[g2]: status=exact N/N` line was emitted on stdout/stderr or
syslog (0 faults, 4096/4096 exact pixels). Follow-up: add diagnostic logging for the exact
`g2_runtime` refusal mask bit and re-capture live.

### 5.3 W9-GFXOFF soak — honest no-entry and `edc_gfx_max_consec=4`
Gate 4 completed safely (`exit_code=0`, `abort_reason=""`, `hard_bit_samples=0`, 0 faults,
WindowServer PID `204` stable, `debug.phx_gfxoff=0` restored) but reported `pass=false`:
`entries_delta=0` because active desktop load (`busy=26.5%`, `zc_flips_delta=2403`) prevented
`500 ms` idle GFXOFF entry, and kernel `debug.phx_pm_edc_gfx_max_consec=4 > 2` under active
load (CSV `max_consecutive_edc_gfx_csv=1`, temps `33.1–38.8 °C`, 0 hard bits). `PHX_GFXOFF=0` /
`PHX_SDMA_UNHALT=0` remain default-OFF; a true quiet-desktop idle test and a Wave 10 policy
review of the kernel consecutive counter are required before any GFXOFF idle-power claim.
**Build-36 key reconciliation:** `debug.phx_sdma6_*` sysctls do not exist on `kKextBuild=36`;
SDMA state is observable via `debug.phx_gfxoff_sdma_*` and ioreg `phx-sdma0-halted`.

### 5.4 P12-1 standalone `NVMTL_WS_HOTPATH_OPT` A/B
Still pending owner-approved `NVMTL_WS_HOTPATH_OPT=0` vs `=1` `sample WindowServer` dumps plus
the Liquid Glass visual check; evaluate with the fixed read-only
`tools/bench/p12_ws_hotpath_ab.py`.

### 5.5 Observer VRAM-threshold flake
`render_tessellation_safety_gate` is a pure telemetry observer (0 GPU submits) whose 32 MiB
VRAM-delta cap can trip when its 5 s window overlaps settling from preceding cases; a
pre-warm/`post_settle_sec` segment remains a Wave 10 follow-up.

### 5.6 Additional honest caveats
- **`phx-vcn.sh` live copy:** the repo `tools/launchd/phx-vcn.sh` carries the PR #172 quote fix
  and is shipped in the release archive; the live `/Library/Application Support/Nullarc/phx-vcn.sh`
  copy is only updated by an owner-approved sync.
- **VP9 boundary:** macOS x86_64 VideoToolbox broker returns `-12906` before plugin dispatch;
  `vp09` remains experimental and opt-in only (excluded from the default 5-codec bundle).
- **Deferred / out of scope:** external display bring-up (HDMI / USB-C DP), S3/S0ix/S4
  sleep/wake, VCN 4.0.2 B-frame encode, and hardware generalization beyond `gfx1103`.
- **Stage 3 residual:** the last 2/113 Stage 3 graphics shaders remain
  `UNSUPPORTED:VISFN:table` and stay intentionally fail-closed; no dylib ABI change.

---

## 6. Upgrade & Rollback Instructions

### 6.1 Upgrade (owner-approved, never automatic)
1. Download `nullarc-v0.11.0-macos26-x86_64.tar.gz` and `SHA256SUMS.txt`, then verify:
   ```sh
   shasum -a 256 -c SHA256SUMS.txt
   ```
2. Review `MANIFEST.txt` (every row's SHA-256 / UUID / CDHash and the 9 unique
   `NMTrustList.kext` CDHashes) and `RELEASE_NOTES.md` inside the extracted
   `nullarc-v0.11.0-macos26-x86_64/` directory.
3. Stage the new `NVMTLDriver.bundle` + `NMTrustList.kext` + `PhxBringup.kext` and apply with
   the atomic swap flow (`tools/nullarc-ctl swap` / `trust-sync`, or the staged installer
   scripts):
   - `renamex_np(..., RENAME_SWAP)` only; never overwrite or `codesign` a live
     `NVMTLDriver.bundle` in place.
   - Regenerate AuxKC preserving all existing AuxKC kexts (`PhxAccel`, `NMTrustList`, plus
     the pre-existing Apple kexts — exact 5 bundle IDs on this host).
   - Keep `nvrm610.conf` written strictly in place (preserve its hardlink inode `7384478`) and
     `app-profiles.conf` unchanged (inode `14954851`).
   - `PhxBringup.kext` (`3D16E706`) and `NMTrust.kext` belong in OpenCore
     `EFI/OC/Kexts`; EFI writes are owner-approved and out of scope for automated steps.
   - Keep `phxdebug=1` synchronized with sealed `boot_args_sha256` configs where legacy
     `mesboot` hosts still require it.
4. Reboot (owner-approved) and verify:
   ```sh
   ioreg -rn PhxBringup | grep -E 'phx-build|phx-boot-state|phx-debug'
   sysctl debug.nmtrust_hashes debug.nmtrust_elsewhere
   codesign -dv --verbose=4 .../PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver
   python3 tools/nullarc_health_check.py --strict
   ```
   Expected: `phx-build=36`, `phx-boot-state=2`, `phx-debug=No`, `nmtrust_hashes=9`,
   `nmtrust_elsewhere=0`, `PhxBringup` `3D16E706`, `NVMTLDriver` `C5AD9EDF` / `211e669a…`,
   139/256 OIDs live, health **8/8 PASS**, and all 7 fault counters +
   `debug.phx_vcn_gpuvm_faults` = `0`.

### 6.2 Rollback
- **From Wave 9A to Wave 8C (`E97BF87A` / `EF2AD9F4`):**
  `/private/var/db/nullarc-wave9-20261221/rollback-wave9.sh --apply` (restores the backed-up
  `NVMTLDriver.bundle` + `NMTrustList.kext` via atomic swap, rebuilds the 5-kext AuxKC, and
  restores the EFI `PhxBringup.kext` with `config.plist` parity check; backup verified intact).
- **From Wave 8C to Wave 8 Stage S2 (`31901BF4`):**
  `/private/var/db/nullarc-wave8c-20261221/rollback-wave8c.sh --apply`.
- **From Wave 8 to `v0.9.0`:**
  `/private/var/db/nullarc-wave8-20261221/rollback-wave8.sh --apply`.
- **Emergency Recovery Terminal:** `tools/recovery-rescue.sh` provides zero-dependency
  `--safe-mode`, `--restore-backup`, and `--restore-efi` modes.
- **Never** auto-reboot, reset NVRAM, alter SIP/AMFI, or overwrite live `NVMTLDriver.bundle`
  in place.

---

## 7. Known Boundaries & Safety Invariants

- **`kKextBuild=36`:** fixed contract; host startup contracts refuse build 37.
- **Boot baseline:** zero-`phxdebug=1` in-kernel boot (`phx-build=36`, `phx-boot-state=2`,
  `phx-startup=31`, `phx-debug=No`); legacy `mesboot` hosts must keep `phxdebug=1`
  synchronized with sealed `boot_args_sha256` startup configs.
- **Wave32 compute interlock:** preserve `NVMTL_COMPUTE_WAVE_SIZE=32`, the Wave32
  `RADV_PERFTEST` token, and scoped `NVMTL_ALLOW_NN` with exact bounded process names only.
- **Atomic swap only:** never overwrite or `codesign` live `NVMTLDriver.bundle` in place;
  preserve the `nvrm610.conf` hardlink inode; never auto-reboot or mutate EFI/NVRAM/SIP/AMFI
  automatically.
- **VCN GPUVM opt-in:** `debug.phx_vcn_gpuvm=1` remains guarded by build 36 + 7 fault
  counters + `debug.phx_vcn_gpuvm_faults` + kill switch.
- **GFXOFF default-OFF:** `PHX_GFXOFF=0` / `PHX_SDMA_UNHALT=0` remain default-OFF; never
  loosen the fail-closed soak gate without owner-approved PMFW evidence.
- **Do not merge/tag/publish:** merge, tag creation, and GitHub Release publication require
  fresh explicit owner approval.

---

## 8. Verification Summary (Offline)

| Gate | Command | Expected |
|---|---|---|
| Release bundle unit suite | `nice -n 15 python3 -B tests/test_build_release_bundle.py` | PASS |
| v0.8.0 pipeline/release suite | `nice -n 15 python3 -B tests/test_release_v080_pipeline.py` | PASS |
| Phase 15 loader/roadmap suite | `nice -n 15 python3 -B tests/test_stage3_phase15_loader_unblock.py` | PASS (roadmap tokens preserved) |
| v0.11.0 synthetic bundle | `nice -n 15 python3 -B tools/build_release_bundle.py --version v0.11.0 --synthetic-fixture --dry-run --json` | exit 0, `kext_build=36`, `trust_cdhash_count=9` |
| Privacy audit (full repo) | `nice -n 15 python3 -B .github/scripts/privacy_audit.py` | 0 violations |
| Privacy audit (diff) | `nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main` | 0 violations |
| Merged `main` offline CI (Stage S1) | `nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2` | 54 PASS / 0 FAIL / 0 TIMEOUT / 0 SKIPPED |
| Release archive pre-flight | `nice -n 15 python3 -B tools/build_release_bundle.py --version v0.11.0 --stage-dir .../stage --out-dir .../dist --json` | round-trip PASS, 9-CDHash parity, 0 privacy findings |
