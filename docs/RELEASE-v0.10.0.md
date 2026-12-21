# NullArc v0.10.0 Release Notes (Wave 8 + Wave 8B + Wave 8C)

> **Status: RELEASE-PREP — live hardware acceptance complete; NOT merged, NOT tagged, NOT published.**
> This document accompanies the release-prep PR `AgnoyZ/release-v0.10.0-prep` based on
> `origin/main` `eb58224271f14f4d8764cb6d6f55bd11f2620947` (PR #176). Final `v0.10.0` PR merge,
> git tag creation, and GitHub Release publication remain **pending explicit owner sign-off**.
> Nothing in this document authorizes live EFI, AuxKC, NVRAM, SIP, AMFI, kext, or GPU/VCN
> mutations.
>
> All live-observed values below were recorded from the actual owner-approved Radeon 780M
> (`gfx1103`, macOS Tahoe 26.7.2 `25G332`) Stage S2 and Wave 8C post-reboot acceptance runs;
> none were inferred from offline tests or fabricated. Offline gates and synthetic fixtures
> never authorize a hardware acceptance claim.

---

## 1. What Shipped in Wave 8 (PRs #171–#176)

`v0.10.0` rolls up the Wave 8 full-stack (PRs `#171`–`#176`), all merged on `origin/main`
`eb58224271f14f4d8764cb6d6f55bd11f2620947` and live-verified on the Radeon 780M (`gfx1103`)
with **all 7 fault counters + `debug.phx_vcn_gpuvm_faults` = 0**.

| PR | Lane | Scope |
|---|---|---|
| `#171` | **W8-K1 / W8-K2** | `PhxBringup` v2 sysctl OID cap `oids[128]` → `oids[256]` (`kKextBuild=36` unchanged), restoring the 7 dropped PM power-limit/STAPM rows (KI-11); SMU 13.0.4 `EDC_GFX` (`4096`) root-cause diagnosis (KI-10) with the GFXOFF soak gate kept fail-closed. |
| `#172` | **W8-E1** | `phx-vcn.sh` quoted-`ioreg` backing WARN fix (real `bar0`/short-pool fallbacks still WARN), window-normalized + 3-segment Safari zero-copy liveness threshold, and the read-only `tools/bench/p12_ws_hotpath_ab.py` WindowServer `sample` A/B harness with offline fixtures. |
| `#173` | **W8-N1 / W8-N2** | Unified `NVMTL_BACKEND=native` transport init (`allow_system_iokit=1`, borrowed/owned lifecycle, fail-closed RADV fallback), G2 IOSurface VMID-B shadow-diff coverage, and headless `CAMetalLayer` `nextDrawable`/`presentDrawable:` present closure + `metal_native_present_probe`. |
| `#174` | **W8-C1 / W8-C1b** | Stage 3 Phase 17 post-tessellation vertex-shader lowering (direct + argument-table patch argument layouts) and the `quant_matmul_gemv` native Set-0 PC-mask fix so the `tg 32x2x1` GEMV workload hits native AIR/ISA instead of RADV fallback. |
| `#175` | **Wave 8B (RC1/RC2/RC3)** | 120 Hz WindowServer stutter root-fix: `commitAndWaitUntilSubmitted` no longer becomes a full GPU-completion wait on WindowServer's main thread (RC1), surface-keep / hot-path import composition improvements (RC2), and `debug.phx_wait_timeout_last_{pid,queue,seq,fence,count}` attribution for the documented 20 ms slice counter (RC3, KI-13). |
| `#176` | **Wave 8C (Item 229)** | Surface-keep byte accounting fix: sum `_surfKeepBytes` per keep entry (descriptor variants are distinct roots), scope the 128-entry / 512 MiB budget to WindowServer and restore 64 / 256 MiB for other processes. Fixes the post-Wave-8B host-import saturation and WindowServer stutter (KI-14). |

---

## 2. Verified 780M Live Stack (`0` GPU / Display / VCN Faults)

Verified on **ThinkBook 16 G6+ AHP** (AMD Ryzen 7 8845H, Radeon 780M / RDNA 3 `gfx1103`,
2560×1600 120 Hz eDP, macOS Tahoe 26.7.2 `25G332`), strict AMFI via `NMTrust.kext` +
`NMTrustList.kext`, SIP `0x803`, zero-`phxdebug=1` in-kernel boot (`phx-build=36`,
`phx-boot-state=2`, `phx-startup=31`, `phx-debug=No`).

### 2.1 Kernel & Power (`PhxBringup` `EF2AD9F4`)

- **W8-K1 live:** `PhxBringup.kext` UUID `EF2AD9F4-9844-3BB0-BB36-CB0C62D5D395` carries the
  `oids[256]` table (`kKextBuild=36`). **134/256 OIDs live**, including the restored 7 STAPM /
  power-limit rows (`debug.phx_pm_power_limit_{mw,hold,applied,errors,rejected}`,
  `debug.phx_pm_stapm_opn_mw=54`, `debug.phx_pm_stapm_cur_mw=50`) and the 5
  `debug.phx_wait_timeout_last_{pid,queue,seq,fence,count}` rows.
- **W8-K2 live (read-only observation):** `debug.phx_gfxoff` stayed **0** throughout the 20 s
  Stage S2 window; GFXOFF was never armed and the fail-closed soak gate was not loosened.
  `debug.phx_pm_throttler` toggled only `SPL` (`0`/`1`); `EDC_GFX` (`4096`) was not observed
  in that window. The P12-3 GFXOFF soak remains **PENDING** for Wave 9A (see §5.2).
- `PhxAccel.kext` `F7775D61-CFF7-3610-B018-D196DB13732B`, `SMCPhxSensor.kext`
  `5425B172-CAFB-32D7-846C-59A060F2F3CF` (11 SMC keys), `PhxCPPC.kext`
  `C21B84A9-8BBA-3D35-95DD-92322FE3D8CD`, `NMTrust.kext`
  `E5E800F4-1D9D-3636-95B5-68C2C8EA5672` — unchanged live baseline.

### 2.2 WindowServer 120 Hz Stutter Root-Fix (Wave 8B + Wave 8C)

Stage S2 (Wave 8B, `NVMTLDriver` `31901BF4`) confirmed RC1 live: `waitUntilScheduled` on the
compositor main thread fell from **37.4 % → 2.07 %** of `CGXUpdateDisplay`, and the
`CoreDisplay::DisplayPipe::RunFullDisplayPipe` wait branch dropped **98 → 0**; `IOSurfaceCopyValue`
tag-bump samples dropped **8 → 0**; `debug.phxfb_zc_async_wait_us_max` stayed **0** with a
healthy ~120 Hz VBL cadence.

Wave 8C (`NVMTLDriver` `E97BF87A`) eliminated the remaining host-import saturation and stutter:

| Metric | Before (Wave 8 `31901BF4`, 16:45 sample) | After (Wave 8C `E97BF87A`, 17:28 sample) | Delta |
|---|---|---|---|
| `debug.phx_mem_ref_host` | `9,698 → 38,760+` (climbing) | **`0`** (flat across 15 s series) | **−100 %** |
| `debug.phx_mem_ref_cap` | `7` | **`0`** | **−100 %** |
| `debug.phx_mem_bytes` / peak | `5.46 GiB` / `6.44 GiB` | **`588 MiB`** / **`651 MiB`** | **−89 %** |
| `WindowServer` (PID 204) CPU / RSS | `68–83 %` / `~1.0 GiB` | **`7.7–11.2 %`** / **`557 MiB`** | **~7× CPU** |
| `CGXUpdateDisplay` active samples | `1,669` | **`213`** | **−7.8×** |
| `nvmtl_vk_image_write` | `356` (`21.3 %`) | **`0`** (`0.0 %`) | **Eliminated** |
| `nvmtlSurfaceIn` | `414` (`24.8 %`) | **`0`** (`0.0 %`) | **Eliminated** |
| `newTextureWithDescriptor:iosurface:plane:` | `338` (`20.3 %`) | **`4`** (`1.9 %`) | **−98.8 %** |
| `radv_alloc_memory` | `264` (`15.8 %`) | **`7`** (`3.3 %`) | **−97.3 %** |
| `nvmtl_vk_image_destroy` | `133–147` (`8.0–8.8 %`) | **`0`** (`0.0 %`) | **Eliminated** |
| `phx_ss_export` | `36` (`2.2 %`) | **`0`** (`0.0 %`) | **Eliminated** |
| `waitUntilScheduled` (RC1) | `37` (`2.2 %`) | **`2`** (`0.9 %`) | Preserved |

`debug.phx_pm_stapm_cur_mw` held rock-steady at `50 W`, `memclk` at `937 MHz`, `zc_flips`
advanced ~`+41` per 3 s, `debug.phxfb_zc_async_wait_us_max = 0`, all fault counters `0`.

### 2.3 Native Metal Unified Bus, G2 Render & Present (W8-N1 / W8-N2)

- **W8-N1:** `NVMTL_BACKEND=native` logged
  `native bus: NVMTL_BACKEND=native (transport_source=1 bus_created=1 failures=0)` — the
  borrowed/owned transport now initialises cleanly (no RADV fallback).
- **W8-N2 G2 render:** `metal_native_render_g2_probe --live` with
  `NVMTL_RENDER_BACKEND=native NVMTL_RENDER_ALLOW_PROC=metal_native_render_g2_probe
  NVMTL_RENDER_G2=1 NVMTL_AIR_GRAPHICS_COMPILER=nir NVMTL_RENDER_SHADOW_DIFF=1
  NVMTL_RENDER_MULTIPASS=1` passed **11/11 checks** across 10 scenes, every scene exact
  `4096/4096` pixels (including `iosurface_vbo_triangle` and `iosurface_textured_load` with
  non-zero color0 VA through selector-23 VMID-B).
- **W8-N2 present:** `metal_native_present_probe --live` with `NVMTL_RENDER_PRESENT=1`
  executed `present_requests=1`, pixels exact `4096/4096`, `state=ok`; default (unset) RADV
  control path shows zero regression (11/11 exact; present gate off).
- **Honest caveat (§5.1):** the headless `CAMetalLayer` exposes no WindowServer drawable
  descriptor (`va=0x0`), so the *native* `objc.present` path defers to the RADV present
  fallback; forcing the unified bus on the same headless drawable fail-closes correctly
  (`reason 6 / INVALID_ARG`). Windowed drawable live verification is a Wave 9A item.

### 2.4 Stage 3 AIR → NIR → ACO (W8-C1 / W8-C1b)

- **W8-C1b:** `metal_native_compute_p3_probe --live --workload all` with
  `NVMTL_COMPUTE_BACKEND=native NVMTL_COMPUTE_P3=1 NVMTL_COMPUTE_WAVE_SIZE=32` +
  Wave32 `RADV_PERFTEST` + `NVMTL_AIR_COMPILER=nir`: **4/4 workloads bit-exact**
  (`max_abs_err=0.000000e+00`). The `quant_matmul_gemv` workload (`tg 32x2x1`) now logs
  `AIR compiler hit ... (552 B ISA, ... bindings valid)` instead of the Wave 7
  `native Set-0 ISA compile/extract REFUSED -- radv fallback`.
- **W8-C1 Phase 17:** offline suite 16 tests OK (10 contract PASS + 6 Mesa-gated skips);
  direct ctypes compile against the installed `libnullarc_air_nir.dylib` (`CD31CFEF`) passed
  **25/25 checks** for both direct and argument-table post-tessellation VS fixtures
  (`isa_bytes=588` / `652`, `wave_size=32`, last word `0xBFB00000` `s_endpgm`).
- **ABI unchanged:** exact **6 exports** / exact **3 `/usr/lib` dependencies**
  (`libc++.1.dylib`, `libSystem.B.dylib`, `libz.1.dylib`), Graphics ABI v2.

### 2.5 VCN 4.0.2 Media & Compatibility Matrix

- Live compat matrix (`--suite all`): effective **PASS=11 / FAIL=0 / SKIPPED=9 / ABORTED=0**
  (one transient observer VRAM-threshold flake on `render_tessellation_safety_gate`, 2/2 PASS
  on isolated rerun). `video_vcn_probe_1080p` and `video_vcn_probe_4k_hevc_main10` passed with
  `errors=0 resets=0` and 0 BO drain; 4K zero-copy decode hashes remain identical at
  `debug.phx_vcn_gpuvm=0` and `=1`.
- `debug.phx_vcn_gpuvm=1`, `debug.phx_vcn_gpuvm_faults=0`, arena `uma-wb-chunk` /
  `134217728`; post-reboot `phx-vcn.sh` log emits the unquoted `backing=uma-wb-chunk` (PR #172
  quote fix active, 0 false quote-WARNs).
- `tools/nullarc_health_check.py --strict`: **8 PASS / 0 WARN / 0 FAIL** (pre- and post-test).
- `nvrm610.conf` inode `7384478`, `app-profiles.conf` inode `14954851` — unchanged.
- VP9 remains the documented macOS x86_64 broker `-12906` boundary (not claimed hardware).

---

## 3. Live-Verified Binary Identities (`v0.10.0` Package)

| Component | Mach-O UUID | CDHash (20B SHA-256) | Notes |
|---|---|---|---|
| `NVMTLDriver.bundle` `NVMTLDriver` | `E97BF87A-FD53-32FF-88E3-CE19A7BD0615` | `85041458397ef2f83b687aa572abdbb5d68f1dcc` | Wave 8B RC1/RC2/RC3 + Wave 8C PR #176 per-root byte accounting & process-scoped caps; SHA-256 `6cb925b8576e8fc65f66acaa1578d81359e2b2726b3634863fd6ba2a85583a26` |
| `libnullarc_air_nir.dylib` | `CD31CFEF-E4FE-3B14-BF03-38EB92DBB025` | `52d75c9833b326e1046b7553e83159b5bb13c094` | Stage 3 Phase 17 post-tessellation VS lowering + W8-C1b GEMV Set-0 fix; exact 6 exports / 3 `/usr/lib` deps; SHA-256 `24fb73952ec6126ab2c94487a2969a1dfe8451852da4341ee88d6a36b66dea13` |
| `libnvmtl_translate.dylib` | `0B6419BA-D4DF-314D-8DEF-76353CA75FCA` | `931f1cfe65e080cc0e168db409ae659f97db40b7` | Unchanged live; 19-export B-36 ABI; SHA-256 `620d20749a296be50e2481cc10e62b24197798ed9c6d1a5cfcc6d8e5f6803181` |
| `libphxvcnvt.dylib` / `libnmxvt.dylib` / `libnvencvt.dylib` | `23C46695-70CB-3B71-8FE5-B2B5465F5C1B` | `e29a90fe7135528213861a4d5a4f3eb6e76a23e4` | Unchanged live; same signed bytes (3 images → 1 CDHash); 18 exports; SHA-256 `6a0add619f563c4cfb8df8448fa690e5026b98c44f27203e3dd05ab1fac81a82` |
| `air-runtime/libLLVM.dylib` | `5A4BA5B9-8C96-3773-AEF4-E91B8AC7A708` | `cc6e91c737330392ed8e5c111495866d2b4975c4` | Unchanged live; SHA-256 `c8f4db33ebf63a2e691690435b4a8bf470c0f307b10a09a0c8c58930f0dc499d` |
| `air-runtime/libzstd.1.dylib` | `A349ACD6-7693-3C78-B0E9-5B6950599D4F` | `eb0b2195688537171afec10e8442b0beca54f516` | Unchanged live; SHA-256 `261ca1b875b5f4bbc6b01d405cabc61d9ad9988f0aaab59e420f5b14ec94a0e3` |
| `libvulkan.1.4.362.dylib` | `FD3F9488-8D71-3BF6-83D9-D08A42E1A601` | `76382ae84de9b3f51308d889e47f38c6d50ede2f` | Unchanged live; SHA-256 `dc81d04917bd1aad88b2ec150ff3150f44dd24b786b227874492aae62e7c9c6e` |
| `libvulkan_radeon.dylib` | `CA6BCA4B-CA86-3416-B696-9283FE158C6C` | `8b3c737ffbab111c3f9c95ba81c14a5f0c985219` | Unchanged live; SHA-256 `4725e09eb36657ac9494e4d51f33993ca3ebb94c454b5cfa22fa6f7328f2b7ef` |
| `PhxVcnVideoDecoder.bundle` binary | `65EF6591-E6A4-34AD-85DD-211F13359EE2` | `ed3251db5b7808d59254887acfb0166a6d5e67c0` | Unchanged live; exact 5-codec default (`avc1`, `avc3`, `hvc1`, `hev1`, `av01`), 0 DRM, no `vp09`; SHA-256 `342c08bd6b8d915899fbf36eaeea11a0027d1b471c62a038286974a66a42db63` |
| `PhxBringup.kext` binary | `EF2AD9F4-9844-3BB0-BB36-CB0C62D5D395` | `3a413d40599327349f2d7444f0c1752d9e05bc90` | `kKextBuild=36`, `oids[256]`, 134/256 OIDs live; SHA-256 `16dfe0eb8526c91d8fa323c6b2d94ee92962394ee3d7045b79bf069883b02e47` |
| `PhxAccel.kext` binary | `F7775D61-CFF7-3610-B018-D196DB13732B` | `601a2436e64d941d75303d7348a28db6517be116` | Unchanged live; SHA-256 `9682888f61749dc7875c8fa5491f2001cba64f20c619f46a3d854a70d63cc3a4` |
| `SMCPhxSensor.kext` binary | `5425B172-CAFB-32D7-846C-59A060F2F3CF` | `449d1c87e68562060f30c8b8c2b4d54abed1695a` | Unchanged live; 11 SMC keys; SHA-256 `e74f5b290fbef558a1a76a9018e6f5765d9999d9b39df44b495b1844a5760ec3` |
| `NMTrust.kext` binary | `E5E800F4-1D9D-3636-95B5-68C2C8EA5672` | `6f22d134bc08eac32e8aee1b26fa7c7264693cb4` | Unchanged live; SHA-256 `25616cb63c24c60fd3c5670db77d679acf7317160f71401c05f03c2620683c9b` |
| `NMTrustList.kext` | bundle CDHash `bb5c694ef3ea6d225ce35764e50501c634064410` | **9 unique CDHashes across 11 trust images** | Regenerated for `E97BF87A`; `Info.plist` SHA-256 `427162b9f6b0e6eea285213ca8120a6d3d32ec3b76d170f8c193992377b9d477`; `debug.nmtrust_hashes=9`, `elsewhere=0` |
| `PhxCPPC.kext` (live baseline) | `C21B84A9-8BBA-3D35-95DD-92322FE3D8CD` | `60d68e36feb86fa9890178d37ea0a11866375b5b` | Unchanged live; not rebuilt |

**`NMTrustList.kext` 9 unique CDHashes (11 trust images, 0 stale / missing / duplicate):**

| # | CDHash (20B) | Trust image |
|---|---|---|
| 1 | `85041458397ef2f83b687aa572abdbb5d68f1dcc` | `NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` (changed: `E97BF87A`) |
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

The real `v0.10.0` archive is assembled outside the repository in
`/Users/Shared/nullarc-v0.10.0-release-20261221/` and packaged with
`tools/build_release_bundle.py --version v0.10.0 --stage-dir .../stage --out-dir .../dist`
(the bundler maps `v0.9.0+` tags to its `v0.9.0` gate profile, which enforces the Wave 7
source/doc invariants in addition to every Wave 6 / `v0.8.0` gate: `kKextBuild=36`, 4-token
PCI ID match, exact 9-CDHash `NMTrustList.kext` parity, exact 6-export / 3-system-lib
`libnullarc_air_nir.dylib`, 18-export `libphxvcnvt.dylib`, strict 5-codec default video
bundle, optional 19-export translator ABI, ACPI SSDT checksum, recovery/install checks, and
privacy audit).

Exact archive byte size, SHA-256, manifest counts, `codesign` results, and round-trip
verification are recorded in the external pre-flight report
`/Users/Shared/nullarc-v0.10.0-release-20261221/V0.10.0-RELEASE-PREFLIGHT.md`; release
artifacts stay outside the repository and nothing is tagged or published.

---

## 5. Known Limitations, Deferred Items & Honest Boundaries

### 5.1 Headless `CAMetalLayer` present fallback (`va=0x0`)
The W8-N2 present closure passes (drawable present executed, pixels exact 4096/4096,
`state=ok`), but the *native* `objc.present` path defers to the RADV present fallback because
a headless `CAMetalLayer` exposes no WindowServer drawable descriptor (`sid=… va=0x0
pitch=256 len=16384 cookie=0`). Forcing `NVMTL_BACKEND=native` on the same headless drawable
fail-closes correctly (`reason 6 / INVALID_ARG`), confirming the guard. A live **windowed**
WindowServer drawable present test remains a Wave 9A item.

### 5.2 W8-K2 `EDC_GFX` / P12-3 GFXOFF soak — still parked safely for Wave 9A
`phx_gfxoff_soak.sh --live` remains **PENDING / NOT ACCEPTED LIVE**. W8-K2 confirmed the SMU
13.0.4 DriverIf 8 bit map (`ThrottlerStatus` bit 12 `EDC_GFX` = `4096`), the exact 160-byte
`SmuMetrics_t` layout, and found no kernel decode / minimal SDMA0-unhalt defect; the
fail-closed gate was deliberately left unchanged. Stage S2 observed only `SPL` (`0`/`1`) over
20 s with `debug.phx_gfxoff=0` throughout (safely parked). Loosening the gate requires Wave 9A
PMFW proof that an asserted `EDC_GFX` is benign for GFXOFF entry/exit.

### 5.3 `newTextureWithDescriptor` descriptor-variant root sharing / `_retiredBackings` (Wave 9A)
Wave 8C reduced `newTextureWithDescriptor:iosurface:plane:` to `1.9 %` of `CGXUpdateDisplay`
(4 samples vs 338) and eliminated the host-import saturation. Follow-up in Wave 9A: descriptor
variants are still distinct keep roots (only cache-hit aliases share a root), and
`_retiredBackings` reclamation/telemetry should be reviewed for long-running compositor
sessions. The earlier RC2 residual (ratio unchanged 18.9 % → 18.1 % in Stage S2 before Wave 8C)
is now superseded by the Wave 8C numbers above.

### 5.4 G2 shadow-diff telemetry sink
`NVMTL_RENDER_SHADOW_DIFF=1` exercises the shadow-diff path (IOSurface scenes pixel-exact
4096/4096), but the staged G2 probe registers no log sink for the diff summary, so no literal
`shadow-diff[g2]: status=exact N/N` line is emitted. Wiring a sink or sysctl counter is a
Wave 9A follow-up.

### 5.5 Observer VRAM-threshold flake
`render_tessellation_safety_gate` is a pure telemetry observer (0 GPU submits) whose 32 MiB
VRAM-delta cap can trip when its 5 s window overlaps settling from preceding cases (+108.4 MiB
observed once; isolated reruns PASS/PASS). A pre-warm/settle segment is a Wave 9A follow-up.

### 5.6 P12-1 standalone `NVMTL_WS_HOTPATH_OPT` A/B
The Wave 8C post-fix sample and the 16:45 pre-fix sample are a cross-build comparison
(`31901BF4` vs `E97BF87A`), not an `NVMTL_WS_HOTPATH_OPT=0` vs `=1` env A/B. The read-only
`tools/bench/p12_ws_hotpath_ab.py` parser is fixed in this release-prep PR (tree-art `:`
prefix and `Total number in stack` terminator) so the standalone env A/B can be evaluated
directly when captured in Wave 9A.

### 5.7 Additional honest caveats
- **OID naming:** `debug.phx_sdma6_*` sysctls do not exist on `kKextBuild=36`; SDMA state is
  observable read-only via ioreg `phx-sdma0-halted` plus `debug.phx_gfxoff` /
  `debug.phx_gfxoff_entries`.
- **`debug.phx_wait_timeouts` (KI-13):** a slow-fence (>20 ms) canary, not a fault; live
  `debug.phx_wait_timeout_last_*` rows attribute the last matched ticket without a `sample`.
- **`phx-vcn.sh` live copy:** the repo `tools/launchd/phx-vcn.sh` carries the PR #172 quote fix
  and is shipped in the release archive; the live `/Library/Application Support/Nullarc/phx-vcn.sh`
  copy is only updated by an owner-approved sync.
- **VP9 boundary:** macOS x86_64 VideoToolbox broker returns `-12906` before plugin dispatch;
  `vp09` remains experimental and opt-in only (excluded from the default 5-codec bundle).
- **Deferred / out of scope:** external display bring-up (HDMI / USB-C DP), S3/S0ix/S4
  sleep/wake, VCN 4.0.2 B-frame encode, and hardware generalization beyond `gfx1103`.

---

## 6. Upgrade & Rollback Instructions

### 6.1 Upgrade (owner-approved, never automatic)
1. Download `nullarc-v0.10.0-macos26-x86_64.tar.gz` and `SHA256SUMS.txt`, then verify:
   ```sh
   shasum -a 256 -c SHA256SUMS.txt
   ```
2. Review `MANIFEST.txt` (every row's SHA-256 / UUID / CDHash and the 9 unique
   `NMTrustList.kext` CDHashes) and `RELEASE_NOTES.md` inside the extracted
   `nullarc-v0.10.0-macos26-x86_64/` directory.
3. Stage the new `NVMTLDriver.bundle` + `NMTrustList.kext` and apply with the atomic swap
   flow (`tools/nullarc-ctl swap` / `trust-sync`, or the staged installer scripts):
   - `renamex_np(..., RENAME_SWAP)` only; never overwrite or `codesign` a live
     `NVMTLDriver.bundle` in place.
   - Regenerate AuxKC preserving all existing AuxKC kexts (`PhxAccel`, `NMTrustList`, plus
     the pre-existing Apple kexts).
   - Keep `nvrm610.conf` written strictly in place (preserve its hardlink inode) and
     `app-profiles.conf` unchanged.
   - `PhxBringup.kext` (`EF2AD9F4`) and `NMTrust.kext` belong in OpenCore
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
   `nmtrust_elsewhere=0`, `NVMTLDriver` `E97BF87A` / `85041458…`, health **8/8 PASS**, and
   all 7 fault counters + `debug.phx_vcn_gpuvm_faults` = `0`.

### 6.2 Rollback
- **From Wave 8C to Wave 8 Stage S2 (`31901BF4`):**
  `/private/var/db/nullarc-wave8c-20261221/rollback-wave8c.sh --apply` (restores the
  backed-up `NVMTLDriver.bundle` + `NMTrustList.kext` via atomic swap and rebuilds the 5-kext
  AuxKC).
- **From Wave 8 to `v0.9.0`:**
  `/private/var/db/nullarc-wave8-20261221/rollback-wave8.sh --apply` (restores the `v0.9.0`
  bundle, trust list, kexts and userspace binaries; backup intact).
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
- **Do not merge/tag/publish:** merge, tag creation, and GitHub Release publication require
  fresh explicit owner approval.

---

## 8. Verification Summary (Offline)

| Gate | Command | Expected |
|---|---|---|
| P12-1 sample parser (incl. tree-art `:` regression) | `nice -n 15 python3 -B tests/test_p12_ws_hotpath_ab.py` | PASS (11 tests) |
| Release bundle unit suite | `nice -n 15 python3 -B tests/test_build_release_bundle.py` | PASS |
| Wave 7 staging unit suite | `nice -n 15 python3 -B tests/test_wave7_staging.py` | PASS |
| v0.10.0 synthetic bundle | `nice -n 15 python3 -B tools/build_release_bundle.py --version v0.10.0 --synthetic-fixture --dry-run --json` | exit 0, `kext_build=36`, `trust_cdhash_count=9` |
| Privacy audit | `nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main` | 0 violations |
| Offline CI | `nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2` | 100% PASS, 0 FAIL / 0 TIMEOUT / 0 SKIPPED |
