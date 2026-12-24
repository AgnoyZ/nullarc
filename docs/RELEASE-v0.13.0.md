# NullArc v0.13.0 Release Notes (Waves 15–18A — Native Metal Breadth, Kernel Observability & Wave 18A Exactness)

> **Status: RELEASE-PREP — merged `main` offline + live 780M acceptance complete; NOT merged, NOT tagged, NOT published.**
> This document accompanies the release-prep PR branch `AgnoyZ/release-v0.13.0` based on
> `origin/main` `75869bb213c258e46b2b5ff04909781cbb2342b4` (PR #231, Waves 15–18A). Final `v0.13.0`
> PR merge, git tag creation, and GitHub Release publication remain **pending explicit owner
> sign-off**. Nothing in this document authorizes live EFI, AuxKC, NVRAM, SIP, AMFI, kext, or
> GPU/VCN mutations.
>
> All live-observed values below were recorded from the owner-approved Radeon 780M
> (`gfx1103`, macOS Tahoe 26 x86_64) Wave 18A Stage S2 post-reboot acceptance run
> (`2026-12-24 20:08–20:18 +0800`, boot `2026-12-24 19:35:52 +0800`), the Wave 18A Stage S1
> pre-reboot verification, the Item 267/268 `PhxBringup` Stage 3 acceptance
> (`2026-12-23 20:11–20:14 +0800`), and the earlier Wave 15B/15C, 16, 17 and 17B live reports.
> None were inferred from offline tests or fabricated. Offline gates and synthetic fixtures
> never authorize a hardware acceptance claim. Honest limitations and no-entry results are
> recorded verbatim in §8.

---

## 1. What Shipped in Waves 15–18A (PRs #205–#231)

`v0.13.0` rolls up Waves 15–18A (PRs `#205`–`#231`), all merged on `origin/main`
`75869bb213c258e46b2b5ff04909781cbb2342b4` and live-verified on the Radeon 780M (`gfx1103`)
with **32/32 Wave 18A live runs rc=0, 64/64 `GATE_OK` / 0 `GATE_FAIL`, all 8 fault counters +
`debug.phx_device_lost` + `debug.phx_mem_ref_pt` = 0**, `WindowServer` PID **`204`** unchanged,
and `tools/nullarc_health_check.py --strict` **8/8 PASS (0 WARN, 0 FAIL)**.

| PR | Lane | Scope |
|---|---|---|
| `#205` | **W15-NM2 (Item 263)** | Native Render G2 real-app dynamic state, full Metal 15-factor × 5-op blend model, dynamic `CB_BLEND_RED..ALPHA`, line-fill mode, 4 T# + 4 S# Set-0 table, `setVertexBytes:`/`setFragmentBytes:` mixed BDAs, and real-app probe scenes. |
| `#207` | **W15-NM1 (Item 262)** | Same-CB multi-pass G2 RTT closure default-ON under `NVMTL_RENDER_G2=1` (kill switch `NVMTL_RENDER_MULTIPASS=0`), 3-pass chain, strict whole-CB fail-closed semantics, multi-pass IB validator, and single-pass shadow-diff span safety. |
| `#208` | **W15-NM2 probe fix** | `metal_native_realapp_e2e_probe` MSL libs/errors/vertex layout/depth fixes and full pixel verification. |
| `#209` | **W15B (Item 264)** | Graphics AIR sparse binding map + real-app G2 binding encode (clear-prefix ISA registration fix, per-draw bytes ring mirroring, full-chain audit). |
| `#210` | **W15C (Item 264)** | G2 color-clear reference ISA `s_code_end` padding registration fix + Metal-convention `PA_CL_VPORT_YSCALE = -h/2` viewport Y fix; real-app full-chain audit. |
| `#211` | **Item 265** | GFX11 hang recovery P0/P1/P2: honest `device_lost` reporting, first-fault capture, reset/soft-reset hardening, and fail-closed native auto-demotion. |
| `#212` | **Item 265 follow-up** | Re-pinned `nvmtl_vk.c` descriptor baseline and refreshed OID-capacity validation pins. |
| `#214` | **Item 267** | `PhxCPPC` DYTC v5 decode/query opcode fix (`DYTC_CMD_QUERY = 0x00000000`) and read-only-default `phx-power-tune --watch` (`PMF_WATCH_WRITE=0`, SPL-cliff criterion fixed). |
| `#217` | **Item 268** | Mesa RADV Darwin `reserved[3..7]` VRAM clamp collision fix (patch 0010 retires the legacy budget decode; patch 0009 duplicate-handle clear) — restores full 4800 MiB VRAM / 4565 MiB `DEVICE_LOCAL` heap. |
| `#218` | **Item 268** | `PhxBringup` 12 KiB static in-kernel log ring (64 × 192 B BSS), root-only selector 114 op 1 readout without `phxdebug=1`, `Refusal::Pt`/`Refusal::Alloc` accounting, and `Space::prepareRange` clean refusal (no silent clamp). |
| `#219` | **Item 267** | `PhxBringup` read-only SMU13 STT/power telemetry: 9 cached sysctls (`vdd_tdc`, `soc_tdc`, `vdd_edc`, `soc_edc`, `skin_temp`, `device_state`, `cur_temp`, `filter_alpha`, `avg_socket_mw`), **181/256 OIDs**. |
| `#220` | **Item 266 (Wave 16)** | Wave 16 integration + CI: W16-NM1 AIR→NIR graphics FC contract (`point_coord`/`base_instance`), W16-NM2 G2 clears/MRT3-4/34 vertex formats/T# breadth/limits/1024-slot LRU shader pool, W16-NM3 13-bucket fallback telemetry, color/sampled VMID-B coherency, auto-demotion, and real-app probes. |
| `#221` | **Item 268** | `phx_log_dump` chunked reader CLI: selector 114 op 1 at 21 entries per call (≤ 4096 B inline), pagination via `from_seq`, `--json`, exit codes 0/1/74/77. |
| `#222` | **Item 267** | `PhxCPPC` DYTC reassert whitelist extended to OEM modes `DUPF` (65 W) and `DUBT` (22 W); strict `[0,3]` enum, no raw 32-bit word injection. |
| `#223` | **Item 267** | `phx-power-tune` opt-in one-shot boot `DYTC_BOOT_MODE` (`dupf`/`duap`/`dubt`); watch stays read-only (`PMF_WATCH_WRITE=0`) with zero `dytc_status` reads. |
| `#224` / `#225` / `#226` | **W17-NM1/NM2 (Item 269)** | Mixed Render+Blit CB coherency/blit chain (event-only blit record drop, 64 KiB-aligned blit interop), G2 coverage matrix, 8 T# + 8 S# fragment slots, additive per-attempt capture diagnostics (`NVMTL_RENDER_G2_LOG=1`), and `metal_wave17_coverage_probe`. |
| `#227` | **W17B (Item 269)** | Offline surgical fixes: multiframe Case C event-only blit record, G2 vertex-format conversion matrix (3-component W=1 / normalized formats), point-sprite `SPI_INTERP_CONTROL_0`/`PA_SU_POINT_SIZE`/`PA_CL_VS_OUT_CNTL` registers, and `TEXTURE_2D_ARRAY`/`DEPTH_2D` kind gate under `GFX_TEX_EXT`. |
| `#228`–`#231` | **Wave 18A (Item 270)** | `SW_64KB_Z_X` tiled-depth T# encoder seam; G2 `SPI_SHADER_POS_FORMAT` POS1 export (`point_sprite_coord` fixed) and 16 B aux vertex-format alignment (`vfmt_matrix` fixed); real Apple AIR `air.static_init` Function Constants indirection (Candidate B) + driver FC hand-off hardening (`fc_true` fixed); integration, offline CI target, and exactness acceptance. |

---

## 2. Verified 780M Live Stack (`0` GPU / Display / VCN Faults)

Verified on **ThinkBook 16 G6+ AHP** (AMD Ryzen 7 8845H, Radeon 780M /
RDNA 3 `gfx1103`, 2560×1600 120 Hz eDP, macOS 26 x86_64), strict AMFI via `NMTrust.kext` +
`NMTrustList.kext`, minimal runtime SIP `0x803`, zero-`phxdebug=1` in-kernel boot. Wave 18A
Stage S2 report: `/Users/Shared/nullarc-wave18a-stage-20261224/WAVE18A-LIVE-ACCEPTANCE.md`
(`2026-12-24 20:08–20:18 +0800`; rollback backup intact at
`/private/var/db/nullarc-wave18a-20261224/`, `--dry-run` rc=0).

### 2.1 Gate S2-0 — Boot / AMFI / Trust / Identity / Health Check (`PASS`)

- **Kernel (`PhxBringup.kext`):** UUID **`2B1E2E5B-BDD7-3BDE-B256-EC5FCB62DC83`**, CDHash
  `693127725017664f03b34d83322ddd5b9493e437`, SHA-256
  `16285f464e8998fa914344c4f4014e8c299eecbaa32d003fdd5365829e30474d` (365,568 B), `phx-build=36`
  (`kKextBuild=36` invariant preserved), `phx-boot-state=2`, `phx-startup=31`, `phx-debug=No`,
  `phx-vcn-fw=True`; **181/256 OIDs live** (Items 265/267/268; 75 headroom).
- **Sysctl inventory:** 9 new read-only SMU13 STT rows (`debug.phx_pm_{vdd_tdc,soc_tdc,vdd_edc,
  soc_edc,skin_temp,device_state,cur_temp,filter_alpha,avg_socket_mw}`), 7 PM power-limit/STAPM
  rows, 5 SMU13 throttler diagnostic rows, 5 `debug.phx_wait_timeout_last_*` rows,
  `debug.phx_vcn_gpuvm=1`.
- **User-space identity:** `NVMTLDriver` UUID **`31D420D2-D0FA-3D70-8A22-06382EB6CDEE`**, CDHash
  **`fb901c0e2919fc9861dd98a2dbcd046b49ce4f11`**, SHA-256
  `c9c42a95390fd85aad0565e602a4e970a6a9e7ef49f7ed328e1ab734b0029cfd` (2,863,152 B), inode
  `22755740` (alias same); `libnullarc_air_nir.dylib` UUID **`E9C202C9-9852-39FF-A646-BD0B5D3D0E85`**,
  CDHash **`adc8e0827abe79f03065d7733922ce9924379d22`**, SHA-256
  `129f421192644b7a2990292bf1c2a3ab6ef915852b2a8839daedd14fe1599b66` (14,407,600 B), inode
  `22755738` (real and alias same), Graphics ABI v2, exact 6 exports / 3 `/usr/lib` deps;
  `nvrm610.conf` inode `7384478` (9 knobs, Wave32 interlock intact); `app-profiles.conf` inode
  `14954851` (3 profiles / 19 rules); `local.nullarc.phx-power-tune.conf` inode `22190705`.
- **AMFI / SIP / Trust / AuxKC:** SIP `0x803`; `boot-args` contains zero `phxdebug=1`;
  `debug.nmtrust_hashes=15`, `debug.nmtrust_elsewhere=0`, `debug.nmtrust_routed=2`,
  `debug.nmtrust_allowed=206` at baseline (delta +350 across the probe suite);
  AuxKC exact **5 bundle IDs** (`AppleMobileDevice`, `HighPointIOP`, `HighPointRR`, `PhxAccel`,
  `NMTrustList`; no `PhxBringup`); live `NMTrustList.kext` on disk carries **15 CDHashes**
  (`22eb361c89b6dec79d2350d3f98faeeb1247532c`, inode `22755725`) because the host retains
  rollback hashes for Waves 15C/16/17/17B. **The shipped `v0.13.0` tarball carries the clean
  release 9-CDHash `NMTrustList.kext`** (§5.2), exact 1:1 parity with the 11 shipped trust images.
- **Loaded kexts:** `NMTrust 1.0.0 E5E800F4`, `SMCPhxSensor 1.2.1 C2B91AF3`,
  `PhxCPPC 1.0.4 48ED9675`, `PhxBringup 1.0.0 2B1E2E5B`, `PhxAccel 0.3 FCEA4C07`.
- **Health / faults:** `tools/nullarc_health_check.py --strict` **8/8 PASS (0 WARN, 0 FAIL)**
  both in baseline and final Gate S2-3; **all 8 GPU fault counters + `debug.phx_device_lost` +
  `debug.phx_mem_ref_pt` = 0 across 64/64 `GATE_OK` checkpoints**; zero panics/hangs/resets;
  `WindowServer` PID **`204`** stable across all gates; `disk0s1` `Mounted: No`;
  `nvram phxfb-boot=1`; worktree clean at `75869bb2`.

---

## 3. Native Metal Milestones (Waves 15–18A)

### 3.1 Wave 15B/15C — Default-On Same-CB Multi-Pass RTT & Real-App G2 Closure (`PASS`)

- **W15-NM1 (PR #207):** the same-CB multi-pass bridge is **default-ON under
  `NVMTL_RENDER_G2=1`** (`NVMTL_RENDER_MULTIPASS=0` is the unconditional kill switch; legacy
  explicit `=1` remains). A 3-pass chain (`Depth32F` + `RGBA8` → `RGBA16Float` → `RGBA8`) runs
  natively with 2 inter-pass barriers, 2 RT-to-texture edges, producer→consumer VMID-B VA parity,
  and `nvmtl_g2_validate_multipass_ib()` per-pass + barrier + EOP-fence validation. Any
  ineligible pass (for example 4x MSAA on Pass 2) fails the **whole CB closed** with zero GPU
  submission and zero BO/lease leak.
- **W15-NM2 (PR #205/#208):** full Metal 15-factor × 5-op blend model (`SEPARATE_ALPHA_BLEND`,
  `MIN`/`MAX` normalization, `CONSTANT_COLOR`/`CONSTANT_ALPHA`), dynamic `CB_BLEND_RED..ALPHA`,
  `setTriangleFillMode:Lines`, 4 T# + 4 S# Set-0 table, per-draw viewport/scissor/cull/winding/
  write-mask deltas, and `setVertexBytes:`/`setFragmentBytes:` mixed BDAs.
- **W15B (PR #209):** graphics AIR sparse binding map + real-app G2 binding encode.
- **W15C (PR #210):** fixed the `s_endpgm` + trailing `s_code_end` registration refusal in
  `nvmtl_native_async_register_shader()` (full padded ISA retained) and the mirrored G2 viewport
  Y transform (`PA_CL_VPORT_YSCALE = -h/2`, matching Metal and RADV); fixed the real-app
  clear-prefix/ISA path.
- **Live result:** `metal_native_realapp_e2e_probe --live` **6/6 scenes PASS, `135/135` native
  G2 draws, `0` RADV fallbacks**, `g2_cb_native=45/45`, `pass/cb=1000000`, `surfshare_live_end=0`.

### 3.2 Wave 16 — G2 Breadth, 13-Bucket Telemetry & AIR→NIR FC/GFX_TEX_EXT Plumbing (`PASS`)

- **W16-NM1 (PR #220):** AIR→NIR graphics Function Constants contract,
  `point_coord`/`base_instance` USER_DATA handling, and graphics ABI v2 FC hand-off plumbing.
- **W16-NM2 (PR #220):** G0 color clears for 1x `RGBA8Unorm`/`BGRA8Unorm`/sRGB/`R8`/`RG8`/
  `RGBA16F`/`RGBA32F` + MRT0..3; MRT count 2 → 4; 34-format VBO decoder (`DST_SEL=(X,Y,Z,1)` for
  3-component); sampled T# breadth (2D-array, explicit formats, compare samplers); `LineStrip`
  topology; draw/pipeline/IB limits raised (`256` draws, `128` pipelines, `32768` IB dwords,
  `1024`-slot shader pool with safe LRU eviction).
- **W16-NM3 (PR #220):** Wave 16 telemetry schema (legacy Wave 14 keys preserved byte-for-byte):
  `g2_attempts`/`submits`/`pass_attempts`/`passes_native`/`g2_cb_*`, hit rates, **13-bucket
  fallback histogram** (`0x1..0x1000`), mixed-encoder / uncommitted-enqueue / event-overflow
  counters, coherency boundary/desync counters, multipass/blit/AIR-NIR/auto-demotion counters;
  color/sampled VMID-B backing + fail-closed coherency; real-app probes
  (`metal_native_realapp_e2e_probe`, `metal_realapp_mtkview_probe`,
  `metal_realapp_scenekit_probe`).
- **Item 265 (PR #211/#212):** GFX11 hang recovery, honest `device_lost`, first-fault capture,
  and fail-closed auto-demotion (≥ 2 native transport failures in 30 s).

### 3.3 Wave 17 / 17B — Mixed Render+Blit CB, 10-Scene Matrix & Multiframe Case C Recovery (`PASS`)

- **W17-NM1 (PR #224/#226):** mixed Render+Blit command buffers keep a single native chain;
  an event-only 0-op blit record is dropped without latching ineligibility (W17B fix for Case C),
  and real blit ops stay on the CP-DMA path. Live targets verified:
  - `realapp --plain-rt`: **1/1 native CB**, `g2=1/0`, `g2_cb_mixed_encoder_fallbacks=0`,
    `blit_native_ok=1`, `blit_native_fallbacks=0`, `g2_coh_radv_boundaries=0`.
  - `realapp --windowed`: **9/9 native CBs**, `present_native_ok=8`, `surfshare_live_end=0`.
  - `metal_realapp_mtkview_probe --live`: **8/8 native**, `g2=8/0`, `g2_coh_desync_rejects=0`,
    `present_native_ok=8`.
  - `metal_native_multiframe_e2e_probe --case C`: recovered **`g2_native_draws=1` /
    `g2_radv_fallbacks=0`**, `air_nir_graphics_hits=2`, `g2_cb_native=1/1`, `bus_takeover_commits=2`
    / `fallbacks=0`, `bus_blit_t2t_ops=1`, `present_native_ok=1`, `surfshare_live_end=0`.
- **W17-NM2 (PR #225/#226):** 8 T# + 8 S# fragment slots (16 Set-0 slots, 512 B table),
  additive per-attempt capture diagnostics (`NVMTL_G2_RENDER_G2_LOG=1`: `capture latch mask=...
  sub=... [names]`), and the **10-scene coverage probe** (`metal_wave17_coverage_probe`:
  `mrt4_clear_blend`, `vfmt_matrix`, `compare_sampler_shadow`, `texture2d_array_sample`,
  `linestrip_prim`, `point_sprite_coord`, `instanced_base_instance`, `fc_shader`,
  `gfx_tex_ext_formats`, `mrt3_depth_stencil`).
- **W17B (PR #227):** driver-side vertex-format conversion for the 34-format matrix (3-component
  W=1, normalized integer formats), point-sprite registers (`SPI_INTERP_CONTROL_0 = 0x086B`,
  `PA_SU_POINT_SIZE`/`MINMAX`, compiled `PA_CL_VS_OUT_CNTL`), and `TEXTURE_2D_ARRAY`/`DEPTH_2D`
  kind gating under `NVMTL_AIR_COMPILER_GFX_TEX_EXT`.

### 3.4 Wave 18A — Exactness Fixes & 10-Scene Matrix (`PASS`, 32/32 Runs, 0 Faults)

`NVMTLDriver 31D420D2` / `fb901c0e` + `libnullarc_air_nir E9C202C9` / `adc8e082`:

- **Fixes verified live:**
  - `point_sprite_coord` — G2 `SPI_SHADER_POS_FORMAT` POS1 export fix: **native PASS
    `4096/4096`** (shadow-diff exact), previously FAIL `3840/4096`.
  - `vfmt_matrix` — 16 B aux vertex-format alignment fix: **native PASS `29/29`** (29 draws,
    1 CB, shadow-diff exact), previously RADV fallback.
  - `fc_shader` — real Apple AIR `air.static_init` indirection (Candidate B) + driver FC
    hand-off hardening: **native PASS `fc_false=4096/4096` and `fc_true=4096/4096`** (2 draws,
    2 CBs, 2 shadow-diff exact), previously `fc_true` mismatch `0/4096`.
  - `texture2d_array_sample` — native PASS `4096/4096` with `NVMTL_AIR_COMPILER_GFX_TEX_EXT=1`.
  - `PHASE15=1 FC=0` single-gate override verified: 2× `refuse mask=0x20 ... AIR function
    constants graphics modules are not supported at runtime (fail closed)`, `g2_native_draws=0`,
    scene PASS `4096/4096` via RADV.
- **Matrix totals (B0–B5):**

  | Run | Scenes | `g2_native_draws` / `g2_radv_fallbacks` | CB native/total | Shadow-diff |
  |---|---|---|---|---|
  | B0 pure RADV control | 10/0 | — | — | — |
  | B1 default native G2 | 10/0 | `35 / 5` | `6 / 11` | — |
  | B2 + `NVMTL_RENDER_SHADOW_DIFF=1` | 10/0 | `35 / 5` | `6 / 11` | **6/6 exact, 0 mismatch** |
  | B3 `FC=1 GFX_TEX_EXT=1` | 10/0 | `38 / 2` | `9 / 11` | — |
  | B4 `FC=1 GFX_TEX_EXT=1` + shadow-diff | 10/0 | `38 / 2` | `9 / 11` | **9/9 exact, 0 mismatch** |
  | B5 `PHASE15=1 FC=0` (`fc_shader`) | 1/0 | `0 / 2` | `0 / 2` | refuse `mask=0x20` |

- **Remaining honest fallbacks:** `compare_sampler_shadow` (default `shader_compile_reject`;
  with `GFX_TEX_EXT=1` `unsupported_state`; RADV passes `4096/4096`) and
  `gfx_tex_ext_formats` (`unsupported_state`; RADV 7/7 `3584/3584`). The Wave 18A-4
  `SW_64KB_Z_X` tiled-depth T# seam is present in the driver but **not live-exercised** by any
  scene because `compare_sampler_shadow` still falls back.
- **Real-app probes (Group A):** A1 `--plain-rt` `2/0` native + `blit_native_ok=1`;
  A2 `--windowed` `9/0` native, `present_native_ok=8`, `surfshare_live_end=0`, 0 SIGABRT;
  A3 MTKView 48 draws, `8/8` native, `present_native_ok=8`; A4 SceneKit `snapshot_1x_ok=4`,
  `snapshot_4x_ok=4`, `g2_native_draws=0`, blockers `vbuf_slot_oob` / `non2d_or_mip_tex`
  (identical to Wave 17B; 4x MSAA fail-closed `0x400`).
- **Group C regression (13 runs, unmodified probes):** identical to Wave 17B, 0 regressions —
  realapp `135/135` native; G2 22-scene/23-check `23/23` PASS (C2b 17/17 shadow-diff exact);
  multipass 4/4; multiframe Case A `60/60`; Case C `1/0`; present probe headless/windowed;
  bus takeover `2/0`; compute P3 `4/4` `max_abs_err=0`.
- **Graduation assessment:** `NVMTL_AIR_COMPILER_FC` and `NVMTL_AIR_COMPILER_GFX_TEX_EXT`
  **remain exact-`"1"` opt-in, default-OFF**; default-OFF `fc_shader` and
  `texture2d_array_sample` fail closed to RADV by design.

---

## 4. Kernel, Power & System Milestones

### 4.1 `PhxBringup 2B1E2E5B` — 12 KiB Log Ring, SMU13 STT Telemetry & Refusal Accounting

- **12 KiB static in-kernel log ring (Item 268, PR #218):** `64 × 192 B + 8 B` BSS ring
  (`src/phxbringup/core/phx_log_ring.h`), lock-free seqlock, allocation-free, no mutex; every
  formatted `phx[E/I/D]` line is recorded before `IOLog`/`os_log`. Readout is additive **selector
  114 op 1**, **root-only without `phxdebug=1`** (`kIOReturnNotPrivileged` for non-root), zero new
  OIDs, zero ABI size change. Single call capped at **21 entries** (`21 × 192 = 4032 B ≤ 4096 B`
  IOKit inline limit), paginated via `from_seq`.
- **`phx_log_dump` (Item 268, PR #221):** standalone C CLI
  (`tools/phx-log-dump/phx_log_dump.c`), 21-entry chunks, `--from-seq`, `--max`, `--json`,
  exit codes 0/1/74/77. Live Stage 3 acceptance: non-root rc 77; root `--max 4` rc 0 with 3
  boot-time entries and no `phx-build != 36` warning; Wave 18A `--max 21` rc 0, **0 kernel error
  lines**.
- **SMU13 STT telemetry (Item 267, PR #219):** 9 read-only cached sysctls from the existing
  `SmuMetrics_t` transfer (`vdd_tdc` +100, `soc_tdc` +102, `vdd_edc` +104, `soc_edc` +106,
  `skin_temp` +112, `device_state` +114, `cur_temp` +116, `filter_alpha` +118,
  `avg_socket_mw` +136); **172 → 181/256 OIDs**, `kKextBuild=36` unchanged. Live 60 s 1 Hz
  waveform confirmed all 9 keys readable and sane (e.g. `skin_temp` 4459–4546 centi-°C,
  `cur_temp` 3375–4209, `avg_socket_mw` 5853–12918 mW); no SPL=1 cliff occurred in the 60 s
  window, so cliff-time correlation remains observational/open.
- **Refusal accounting & `Space::prepareRange` (Item 268):** `Refusal::Pt` is now activated for
  page-table budget/walk refusals, `Refusal::Alloc` for 64 KiB chunk allocation failures, and
  `Space::prepareRange()` returns `NoResources` instead of silently clamping `usedNow + need` to
  `kMaxTables`; `debug.phx_mem_ref_pt` is live-observable and remained 0 in acceptance.
- **Item 265 hang recovery (PR #211/#212):** honest `device_lost`, first-fault snapshot,
  soft-reset hardening, and fail-closed native auto-demotion; all 8 fault counters +
  `debug.phx_device_lost` + `debug.phx_mem_ref_pt` stayed 0.

### 4.2 `PhxCPPC 1.0.4 48ED9675` & `SSDT-DYTC-50W.aml` — 540/400 MHz Cliff Root-Cause Fix

- **Owner-managed OpenCore EFI components (not inside the GPU tarball):**
  `PhxCPPC.kext` `1.0.4` / UUID **`48ED9675-DE9A-37A8-915A-0607C3D7415E`** / CDHash
  `f8c69f6e14528ee41490c69eaa131a7cb4c937de` / SHA-256
  `01c341e718e3c78b27e88fe49edc5537044dd0bf57601cd4ee49f1fa07c428fd` (71,552 B), synced in
  `AgnoyZ/thinkbook-16-g6-ahp-hackintosh` PR #13.
- **Clean 355-byte pre-ALIB `SSDT-DYTC-50W.aml`:** SHA-256
  `820a095aed7c0d5b687fdf294e04b4a4099bc05922f996bf87e0531ba9dcec70` (355 B), synced in
  `AgnoyZ/thinkbook-16-g6-ahp-hackintosh` PR #12. The 425-byte ALIB variant is retired
  (`ALIB(0x0C)` was proven a no-op for `StapmCurrentLimit` in the Item 267 A/B matrix).
- **OEM DYTC modes (PR #222):** strict whitelist `{0=noop, 1=DUAP, 2=DUPF, 3=DUBT}` mapped to
  fixed CB-01 `VPC0.DYTC` SET words; `DUPF` (65 W OEM table) and `DUBT` (22 W) accepted,
  arbitrary 32-bit words rejected `EINVAL` before ACPI.
- **Read-only-default watch & `DYTC_BOOT_MODE` (PR #214/#223):**
  `tools/phx-power-tune/phx-power-tune.sh` defaults to `PMF_WATCH_WRITE=0` (zero sysctl writes,
  SPL-cliff logging only, criterion `(throttler & 0x1) != 0 && stapm_cur < floor`), with opt-in
  `PMF_WATCH_WRITE=1` heals; boot-time one-shot `DYTC_BOOT_MODE=dupf` selects the 65 W OEM
  table. Live Stage 3 acceptance confirmed the daemon survived reboot in read-only mode
  (`watch: read-only diagnostic mode (PMF_WATCH_WRITE=0)`), `phx_pmf_applies=0`, `errors=0`.

### 4.3 Mesa RADV Darwin VRAM Clamp Fix (Item 268, PR #217)

- The legacy Navi48 `reserved[3] & 1` budget decode collided with NullArc's
  `PHXN_VCN_ABI`/`PHXN_SURF_SHARE_VERSION` flags in the shared 192-byte info block and clamped
  every client's VRAM heap to `0` (`DEVICE_LOCAL` 1365 MiB instead of 4565 MiB, `−70.1%`).
  Patch 0010 retires the legacy clamp (`acd_budget_valid()` always false; `AMDGPU_INFO_VRAM_USAGE`
  reports real `vram_total - vram_free`), with patch 0009 clearing the BO table before kext free.
  Offline ASan/UBSan verification: `vram.total_heap_size` `0 → 4800 MiB`,
  `DEVICE_LOCAL` `1365.3359 → 4565.3359 MiB`.

---

## 5. Live-Verified Binary Identities (`v0.13.0` Package)

### 5.1 Staged Release Inventory (16 signed Mach-O; matches `MANIFEST.txt`)

| Component | Mach-O UUID | CDHash (20B SHA-256) | Size (bytes) | SHA-256 |
|---|---|---|---:|---|
| `PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` | `31D420D2-D0FA-3D70-8A22-06382EB6CDEE` | `fb901c0e2919fc9861dd98a2dbcd046b49ce4f11` | 2,863,152 | `c9c42a95390fd85aad0565e602a4e970a6a9e7ef49f7ed328e1ab734b0029cfd` |
| `PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib` | `0B6419BA-D4DF-314D-8DEF-76353CA75FCA` | `931f1cfe65e080cc0e168db409ae659f97db40b7` | 14,669,600 | `620d20749a296be50e2481cc10e62b24197798ed9c6d1a5cfcc6d8e5f6803181` |
| `PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib` = `libnvencvt.dylib` = `PhxGPU/nvmtl/libphxvcnvt.dylib` | `23C46695-70CB-3B71-8FE5-B2B5465F5C1B` | `e29a90fe7135528213861a4d5a4f3eb6e76a23e4` | 626,480 | `6a0add619f563c4cfb8df8448fa690e5026b98c44f27203e3dd05ab1fac81a82` |
| `PhxGPU/NVMTLDriver.bundle/Contents/MacOS/air-runtime/libLLVM.dylib` | `5A4BA5B9-8C96-3773-AEF4-E91B8AC7A708` | `cc6e91c737330392ed8e5c111495866d2b4975c4` | 145,815,248 | `c8f4db33ebf63a2e691690435b4a8bf470c0f307b10a09a0c8c58930f0dc499d` |
| `PhxGPU/NVMTLDriver.bundle/Contents/MacOS/air-runtime/libzstd.1.dylib` | `A349ACD6-7693-3C78-B0E9-5B6950599D4F` | `eb0b2195688537171afec10e8442b0beca54f516` | 748,320 | `261ca1b875b5f4bbc6b01d405cabc61d9ad9988f0aaab59e420f5b14ec94a0e3` |
| `PhxGPU/nvmtl/libvulkan.1.4.362.dylib` | `FD3F9488-8D71-3BF6-83D9-D08A42E1A601` | `76382ae84de9b3f51308d889e47f38c6d50ede2f` | 604,064 | `dc81d04917bd1aad88b2ec150ff3150f44dd24b786b227874492aae62e7c9c6e` |
| `PhxGPU/nvmtl/libvulkan_radeon.dylib` | `CA6BCA4B-CA86-3416-B696-9283FE158C6C` | `8b3c737ffbab111c3f9c95ba81c14a5f0c985219` | 20,875,408 | `4725e09eb36657ac9494e4d51f33993ca3ebb94c454b5cfa22fa6f7328f2b7ef` |
| `PhxGPU/nvmtl/libnullarc_air_nir.dylib` | `E9C202C9-9852-39FF-A646-BD0B5D3D0E85` | `adc8e0827abe79f03065d7733922ce9924379d22` | 14,407,600 | `129f421192644b7a2990292bf1c2a3ab6ef915852b2a8839daedd14fe1599b66` |
| `Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder` | `65EF6591-E6A4-34AD-85DD-211F13359EE2` | `ed3251db5b7808d59254887acfb0166a6d5e67c0` | 36,480 | `342c08bd6b8d915899fbf36eaeea11a0027d1b471c62a038286974a66a42db63` |
| `EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup` | `2B1E2E5B-BDD7-3BDE-B256-EC5FCB62DC83` | `693127725017664f03b34d83322ddd5b9493e437` | 365,568 | `16285f464e8998fa914344c4f4014e8c299eecbaa32d003fdd5365829e30474d` |
| `EFI/OC/Kexts/NMTrust.kext/Contents/MacOS/NMTrust` | `E5E800F4-1D9D-3636-95B5-68C2C8EA5672` | `6f22d134bc08eac32e8aee1b26fa7c7264693cb4` | 55,056 | `25616cb63c24c60fd3c5670db77d679acf7317160f71401c05f03c2620683c9b` |
| `EFI/OC/Kexts/SMCPhxSensor.kext/Contents/MacOS/SMCPhxSensor` | `C2B91AF3-E3A0-359F-AEF8-24EC9407E111` | `e8ac477722798dab5038af1c88eabb3aa173ff17` | 72,048 | `fd81cfe39e1515c022e1d2185710d01f9f8333095001e66a3dd32929f2284588` |
| `Library/Extensions/PhxAccel.kext/Contents/MacOS/PhxAccel` | `FCEA4C07-DF00-3FBA-A413-DA185D5A2090` | `196f1e339fc85ab288d45f8ed5dd7fa5437ffdc7` | 574,384 | `6483a9dc02f29b3909075d48828553ccefdc4028017e3500b91d5e54e42fc294` |
| `gpu/phxctl/phx_boot_bringup` | `EA9EDA32-0D36-3558-B228-C782A77FAE91` | `aa312776f9ff1ba054640d243a25d7ee988a49af` | 32,720 | `cba9c46f8e992dcbaefee3671ad543507f6b8a6da4132880b85df9a5f2b9bdc9` |

### 5.2 `NMTrustList.kext` (Clean Release 9-CDHash Set)

The release `Library/Extensions/NMTrustList.kext` is freshly generated in the release stage
from the staged `PhxGPU/` tree + staged `PhxVcnVideoDecoder.bundle` using
`tools/security/gen-cdhash-manifest.py --emit-trust-list-kext`, then ad-hoc signed only in the
stage (codeless bundle). It carries **exactly 9 unique CDHashes across 11 trust images** (0
missing, 0 stale, 0 duplicate):

- Bundle CDHash: `851eb3c0e92d469102873638a2c35101d2463e51`
- `Contents/Info.plist` SHA-256: `ccb1ed81b9d773a047280b06007b024522f76d4680a69d5c748d01b034770fd8`
- `codesign --verify --deep --strict` PASS; `plutil -lint` OK.

| # | CDHash (20B) | Trust image |
|---|---|---|
| 1 | `fb901c0e2919fc9861dd98a2dbcd046b49ce4f11` | `NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` (`31D420D2`) |
| 2 | `931f1cfe65e080cc0e168db409ae659f97db40b7` | `NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib` |
| 3 | `e29a90fe7135528213861a4d5a4f3eb6e76a23e4` | `libnmxvt.dylib` = `libnvencvt.dylib` = `nvmtl/libphxvcnvt.dylib` |
| 4 | `cc6e91c737330392ed8e5c111495866d2b4975c4` | `NVMTLDriver.bundle/Contents/MacOS/air-runtime/libLLVM.dylib` |
| 5 | `eb0b2195688537171afec10e8442b0beca54f516` | `NVMTLDriver.bundle/Contents/MacOS/air-runtime/libzstd.1.dylib` |
| 6 | `76382ae84de9b3f51308d889e47f38c6d50ede2f` | `nvmtl/libvulkan.1.4.362.dylib` |
| 7 | `8b3c737ffbab111c3f9c95ba81c14a5f0c985219` | `nvmtl/libvulkan_radeon.dylib` |
| 8 | `adc8e0827abe79f03065d7733922ce9924379d22` | `nvmtl/libnullarc_air_nir.dylib` (`E9C202C9`) |
| 9 | `ed3251db5b7808d59254887acfb0166a6d5e67c0` | `PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder` |

### 5.3 Live Baseline Components Not Staged in the GPU Bundle

Matching the `v0.10.0`/`v0.11.0`/`v0.12.0` layout, `PhxCPPC.kext` and the ThinkBook
`SSDT-DYTC-50W.aml` are owner-managed OpenCore EFI components and are **not** inside the GPU
tarball: `PhxCPPC.kext 1.0.4` / UUID `48ED9675-DE9A-37A8-915A-0607C3D7415E` / CDHash
`f8c69f6e14528ee41490c69eaa131a7cb4c937de` / SHA-256
`01c341e718e3c78b27e88fe49edc5537044dd0bf57601cd4ee49f1fa07c428fd`; clean 355-byte
`SSDT-DYTC-50W.aml` SHA-256
`820a095aed7c0d5b687fdf294e04b4a4099bc05922f996bf87e0531ba9dcec70` (also staged at
`extras/firebat-u6c/SSDT-DYTC-50W.aml` in the tarball for reference/installer use). EFI writes
remain owner-approved only.

**Other live baselines:** `phx-vcn.sh` SHA-256
`98a229c4318f149534fd0d98b97fac7891e1ad11f4a85616a9f3007686e6e52c` (20,394 B);
`nvrm610.conf` SHA-256 `e4b8ce8c11b3df264d7850eb127b12157c6e5c9a79684546728fa07452e8c23f`;
`app-profiles.conf` SHA-256 `a624cce8b8f8adcabdf1576973c3d3d510660ce5a7314ee035678648d45174b8`;
`radeon_icd.json` SHA-256 `810b37cbe2c8daaae552d727176fd6273ee907b8b3335c380d55327450ddde90`;
`tools/recovery-rescue.sh` SHA-256
`36dbcf3f6cca92b5d5e6862308cc94dab4589621be17c54a7ef77fd6d1267492`.

---

## 6. Release Archive & Pre-Flight

The real `v0.13.0` archive is assembled outside the repository in
`/Users/Shared/nullarc-v0.13.0-release-20261224/` (`stage/`, `dist/`) and packaged with:

```sh
nice -n 15 python3 -B tools/build_release_bundle.py --version v0.13.0 \
  --stage-dir /Users/Shared/nullarc-v0.13.0-release-20261224/stage \
  --out-dir  /Users/Shared/nullarc-v0.13.0-release-20261224/dist --json
```

- **Archive:** `nullarc-v0.13.0-macos26-x86_64.tar.gz` — **56 manifest records** (54 regular
  files + 2 symlinks: `libvulkan.1.dylib -> libvulkan.1.4.362.dylib`, `libvulkan.dylib ->
  libvulkan.1.dylib`), plus the in-tarball `MANIFEST.txt` (55 extracted regular files + 2
  symlinks). Deterministic (sorted members, normalized mtime/uid/gid).
- **Manifest schema:** `nullarc-release-manifest/2`; **kext build invariant:** `kKextBuild=36`;
  **release profile:** `v0.13.0` (inherits every `v0.12.0` gate — Wave 7 docs, strict 5-codec
  video bundle, 19-export translator ABI, Phase 15 source gate, 26-key
  `SMCPhxSensor 1.2.1` contract — and adds the v0.13.0 Wave 15–18A source gates, the
  clean 355-byte `SSDT-DYTC-50W.aml` length check, and the `docs/RELEASE-v0.13.0.md` inventory).
- **Signed Mach-O binaries:** **16** total (**11** NMTrustList trust images + **4** kexts +
  `phx_boot_bringup`); **7** signed bundles (`PhxBringup.kext`, `NMTrust.kext`,
  `SMCPhxSensor.kext`, `PhxAccel.kext`, `PhxVcnVideoDecoder.bundle`,
  `NVMTLDriver.bundle`, `NMTrustList.kext`) — all `codesign --verify --deep --strict` `rc=0`.
- **NMTrustList.kext parity:** exact **9 unique CDHashes** matching the 11 shipped trust images,
  0 missing, 0 stale, 0 duplicates, no unlisted Mach-O under `PhxGPU/`.
- **ABI/contract gates:** `libnullarc_air_nir.dylib` exact **6 exports / 3 `/usr/lib` deps**;
  `libphxvcnvt.dylib` exact **18 exports** incl. `_PhxVcnVtCreateInstance`;
  `libnvmtl_translate.dylib` exact **19 exports** incl.
  `_nvmtl_translate_set_vertex_amplification_count`; `PhxVcnVideoDecoder.bundle` exact 5 default
  codecs `avc1, avc3, hvc1, hev1, av01`, 0 DRM fourccs, no `vp09`; 4-token PCI ID match
  (`0x15bf1002`, `0x15c81002`, `0x164e1002`, `0x19001002`); `SMCPhxSensor` 26-key
  contract + 3 required `OSBundleLibraries`; `phxfb_bl_gamma`; `SSDT-DYTC-50W.aml`
  signature/length/checksum (355 B, SHA-256 `820a095a…dcec70`);
  `tools/recovery-rescue.sh` zero-dependency modes; `install/install.sh` and
  `install/uninstall.sh`; `kKextBuild == 36` in `src/phxbringup/v2/PhxV2Tables.h` and manifest
  header.
- **Round-trip:** full tarball extraction validated every `MANIFEST.txt` row's SHA-256/size/
  symlink and the archive SHA-256 against `SHA256SUMS.txt`; independent extraction verified
  all 16 Mach-O + 7 bundles via `codesign --verify --deep --strict`, trust parity, and 0 privacy
  findings on extracted text files.

Exact archive byte size, SHA-256, `SHA256SUMS.txt` contents, and independent verification are
recorded in the external pre-flight report
`/Users/Shared/nullarc-v0.13.0-release-20261224/V0.13.0-RELEASE-PREFLIGHT.md` (and the
ready-to-use GitHub Release body `dist/GITHUB-RELEASE-NOTES.md`). Release artifacts stay outside
the repository and nothing is tagged or published.

---

## 7. Upgrade & Rollback Instructions

### 7.1 Upgrade (owner-approved, never automatic)

1. Download `nullarc-v0.13.0-macos26-x86_64.tar.gz` and `SHA256SUMS.txt`, then verify:
   ```sh
   shasum -a 256 -c SHA256SUMS.txt
   ```
2. Review `MANIFEST.txt` (every row's SHA-256 / UUID / CDHash and the 9 unique
   `NMTrustList.kext` CDHashes) and the `RELEASE_NOTES.md` inside the extracted
   `nullarc-v0.13.0-macos26-x86_64/` directory. See `docs/RELEASE-v0.13.0.md` for the
   authoritative Wave 15–18A notes.
3. Stage the new `NVMTLDriver.bundle` (`31D420D2` / `fb901c0e`) + `libnullarc_air_nir.dylib`
   (`E9C202C9` / `adc8e082`) + clean 9-CDHash `NMTrustList.kext` (`851eb3c0`) and apply with the
   atomic swap flow (`tools/nullarc-ctl swap` / `trust-sync`, or the staged installer scripts):
   - `renamex_np(..., RENAME_SWAP)` **only**; never overwrite or `codesign` a live
     `NVMTLDriver.bundle` in place (causes WindowServer `SIGBUS`).
   - Regenerate AuxKC preserving all existing AuxKC kexts (`PhxAccel`, `NMTrustList`, plus the
     pre-existing Apple kexts — exact 5 bundle IDs on this host).
   - Keep `nvrm610.conf` written strictly in place (preserve its hardlink inode `7384478`) and
     `app-profiles.conf` unchanged (inode `14954851`).
   - `PhxBringup.kext` (`2B1E2E5B`, `kKextBuild=36`), `NMTrust.kext` (`E5E800F4`),
     `SMCPhxSensor.kext` (`1.2.1 C2B91AF3`), and the separately-staged `PhxCPPC.kext`
     (`1.0.4 48ED9675`) + clean 355-byte `SSDT-DYTC-50W.aml` belong in OpenCore `EFI/OC/Kexts`
     and `EFI/OC/ACPI`; EFI writes are owner-approved and out of scope for automated steps.
   - Keep `phxdebug=1` synchronized with sealed `boot_args_sha256` configs where legacy
     `mesboot` hosts still require it.
4. Reboot (owner-approved) and verify:
   ```sh
   kextstat | grep -E 'PhxBringup|PhxAccel|SMCPhxSensor|PhxCPPC|NMTrust'
   ioreg -rn PhxBringup | grep -E 'phx-build|phx-boot-state|phx-debug'
   sysctl debug.nmtrust_hashes debug.nmtrust_elsewhere iogpu.wired_limit_mb
   codesign -dv --verbose=4 .../PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver
   python3 tools/nullarc_health_check.py --strict
   ```
   Expected: `phx-build=36`, `phx-boot-state=2`, `phx-debug=No`, `nmtrust_hashes=9` (fresh
   clean release trust list; 15 on the retained rollback host), `nmtrust_elsewhere=0`,
   `iogpu.wired_limit_mb=4096`, `NVMTLDriver` `31D420D2` / `fb901c0e…`, `libnullarc_air_nir`
   `E9C202C9` / `adc8e082…`, `SMCPhxSensor 1.2.1 C2B91AF3`,
   `PhxAccel 0.3 FCEA4C07`, `PhxCPPC 1.0.4 48ED9675`, health **8/8 PASS**, and all 8 fault
   counters + `debug.phx_vcn_gpuvm_faults` + `debug.phx_device_lost` +
   `debug.phx_mem_ref_pt` = `0`.

### 7.2 Rollback

- **From Wave 18A (`v0.13.0`) to Wave 17B:**
  `/private/var/db/nullarc-wave18a-20261224/rollback-wave18a.sh --apply --confirm-rollback`
  (restores the backed-up Wave 17B `NVMTLDriver.bundle` `ADFAD137` / `3975eed4…`,
  `libnullarc_air_nir.dylib` `366AE72B` / `4cd606cb…`, 13-CDHash `NMTrustList.kext`
  `fb889989…`, and AuxKC `048ef02f…` via atomic swap; backup verified intact; dry-run `rc=0`).
- **Earlier stage rollbacks:** `/private/var/db/nullarc-wave17b-20261224/rollback-wave17b.sh`
  (returns to Wave 17 `FAB136AB`) and the prior Wave 14/13/12/11/10 rollback scripts stay
  intact in their `/private/var/db/nullarc-wave*-2026122*/` directories.
- **Emergency Recovery Terminal:** `tools/recovery-rescue.sh` provides zero-dependency
  `--safe-mode`, `--restore-backup`, and `--restore-efi` modes.
- **Never** auto-reboot, reset NVRAM, alter SIP/AMFI, or overwrite live `NVMTLDriver.bundle`
  in place.

---

## 8. Known Limitations, Deferred Items & Honest Boundaries

1. **Two Wave 17 coverage scenes still fall back to RADV.** `compare_sampler_shadow` fails
   closed (`shader_compile_reject` by default because `depth2d` requires
   `NVMTL_AIR_COMPILER_GFX_TEX_EXT=1`; with `GFX_TEX_EXT=1` it hits `unsupported_state`) and
   passes `4096/4096` via RADV only. `gfx_tex_ext_formats` also fails closed
   (`unsupported_state`) with 7/7 `3584/3584` via RADV only. The Wave 18A-4 `SW_64KB_Z_X`
   tiled-depth T# seam is present in the driver but was **not live-exercised** by any scene.
2. **`NVMTL_AIR_COMPILER_FC` and `NVMTL_AIR_COMPILER_GFX_TEX_EXT` remain default-OFF.**
   Both are exact-`"1"` per-process opt-ins; `FC=0` strictly overrides
   `NVMTL_AIR_COMPILER_PHASE15=1` (fail-closed to RADV). No graduation to default-ON is
   claimed; `gfx_tex_ext_formats` native execution and `compare_sampler_shadow` tiled-depth
   coverage remain prerequisites.
3. **SceneKit 1x remains RADV (honest blockers).** `metal_realapp_scenekit_probe --live`
   records `snapshot_1x_ok=4` / `snapshot_4x_ok=4` but `g2_native_draws=0` with
   `vbuf_slot_oob` / `non2d_or_mip_tex` capture blockers (identical to Wave 17B); 4x MSAA
   stays fail-closed (`mask=0x400`).
4. **G2 4x MSAA fail-closed to RADV (`mask=0x800`).** GFX11 has no FMASK/CMASK; MSAA color is
   a tiled addrlib surface (`SW_64KB_R_X`/`S_X`/`D_X` + `SQ_RSRC_IMG_2D_MSAA` T#). G2 rejects
   every MSAA pass before shader compile / ISA registration / Set-0 work
   (`NVMTL_G2_REJECT_MSAA_UNSUPPORTED`) and falls back to RADV (`4096/4096`, 0 faults).
5. **idle GFXOFF remains default-OFF.** `PHX_GFXOFF=0` / `PHX_SDMA_UNHALT=0` are unchanged;
   the quiet-desktop idle A/B and the kernel `edc_gfx_max_consec` policy review remain open.
   No idle-power savings are claimed.
6. **Native opt-in is default-OFF and never auto-enabled for critical processes.**
   `WindowServer`, `loginwindow`, `CoreDisplay`, `Dock`, `WindowManager`, and `SystemUIServer`
   are hard-guarded; `NVMTL_NO_NATIVE_OPTIN=1` remains the kill switch.
7. **PMF is not a hard ≥ 35 W guarantee.** `PhxCPPC 1.0.4` accepts `ALIB(0x0C)=45000` at the
   ACPI layer with 0 errors / 0 disarmed, but the ThinkBook EC/PMFW oscillates
   `StapmCurrentLimit` under load; the Item 267 A/B matrix proved `ALIB(0x0C)` is a no-op for
   `StapmCurrentLimit`, `--watch` writes are not the trigger, and the 540/400 MHz cliff is an
   autonomous PMFW/EC STAPM/STT limit cycle. The OEM `DUPF`/`DUBT` modes and read-only-default
   watch are shipped, but a hard sustained-power guarantee is not claimed.
8. **STT telemetry cliff-time correlation remains open.** The 9 SMU13 STT sysctls are live
   readable (181/256 OIDs), and the 60 s waveform captured `SkinTemp`/`CurTemp`/`AverageSocketPower`
   non-constant; no SPL=1 cliff occurred in that window (`DeviceState` constant 0,
   `FilterAlpha` constant 1), so cliff-time correlation awaits a future owner-approved capture.
9. **VCN / VideoToolbox boundaries.** `vp09` remains excluded from the default 5-codec bundle
   (macOS x86_64 VT broker returns `-12906` before consulting registered factories); VCN 4.0.2
   B-frame encode remains audited/deferred (IPPP default); FairPlay DRM is unavailable on
   Hackintosh SMBIOS configurations.
10. **Deferred / out of scope:** external display bring-up (HDMI / USB-C DP), S3/S0ix/S4 sleep
    and wake, hardware generalization beyond `gfx1103`, Stage 3 residual 2/113 graphics shaders
    that stay fail-closed `UNSUPPORTED:VISFN:table`, observer VRAM settling
    (`post_settle_sec`), and the `NVMTL_WS_HOTPATH_OPT=0` vs `=1` WindowServer `sample` A/B.
11. **`PhxCPPC.kext` (1.0.4 / `48ED9675`) and clean 355-byte `SSDT-DYTC-50W.aml` are not inside
    the staged GPU tarball** (owner-managed OpenCore `EFI/OC/Kexts` and `EFI/OC/ACPI`
    components, matching the `v0.10.0`/`v0.11.0`/`v0.12.0` layout); their identities are
    recorded in §4.2 and §5.3.
12. **`phx-vcn.sh` live copy:** the repo `tools/launchd/phx-vcn.sh` is shipped in the release
    archive; the live `/Library/Application Support/Nullarc/phx-vcn.sh` copy is only updated by
    an owner-approved sync.

---

## 9. Known Boundaries & Safety Invariants

- **`kKextBuild=36`:** fixed contract; host startup contracts refuse build 37.
- **Boot baseline:** zero-`phxdebug=1` in-kernel boot (`phx-build=36`, `phx-boot-state=2`,
  `phx-startup=31`, `phx-debug=No`); legacy `mesboot` hosts must keep `phxdebug=1` synchronized
  with sealed `boot_args_sha256` startup configs.
- **Wave32 compute interlock:** preserve `NVMTL_COMPUTE_WAVE_SIZE=32`, the Wave32
  `RADV_PERFTEST` token, and scoped `NVMTL_ALLOW_NN` with exact bounded process names only.
- **Atomic swap only:** never overwrite or `codesign` live `NVMTLDriver.bundle` in place;
  preserve the `nvrm610.conf` hardlink inode; never auto-reboot or mutate EFI/NVRAM/SIP/AMFI
  automatically.
- **VCN GPUVM opt-in:** `debug.phx_vcn_gpuvm=1` remains guarded by build 36 + 8 fault counters +
  `debug.phx_vcn_gpuvm_faults` + kill switch.
- **GFXOFF default-OFF:** `PHX_GFXOFF=0` / `PHX_SDMA_UNHALT=0` remain default-OFF; never
  loosen the fail-closed soak gate without owner-approved PMFW evidence.
- **Do not merge/tag/publish:** merge, tag creation, and GitHub Release publication require
  fresh explicit owner approval.

---

## 10. Verification Summary (Offline)

| Gate | Command | Expected |
|---|---|---|
| Release bundle unit suite | `nice -n 15 python3 -B tests/test_build_release_bundle.py` | PASS (incl. v0.13.0 profile, Wave 15–18A source gates, 355 B SSDT) |
| v0.8.0 pipeline/release suite | `nice -n 15 python3 -B tests/test_release_v080_pipeline.py` | PASS |
| Phase 15 loader/roadmap suite | `nice -n 15 python3 -B tests/test_stage3_phase15_loader_unblock.py` | PASS (roadmap tokens preserved) |
| v0.13.0 synthetic bundle | `nice -n 15 python3 -B tools/build_release_bundle.py --version v0.13.0 --synthetic-fixture --dry-run --json` | exit 0, `kext_build=36`, `trust_cdhash_count=9`, `smc_total_key_count=26`, `acpi_ssdt_length=355` |
| Privacy audit (full repo) | `nice -n 15 python3 -B .github/scripts/privacy_audit.py` | 0 violations |
| Privacy audit (diff) | `nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main` | 0 violations |
| Offline CI | `nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 1` | 0 FAIL / 0 TIMEOUT / 0 SKIPPED |
| Release archive pre-flight | `nice -n 15 python3 -B tools/build_release_bundle.py --version v0.13.0 --stage-dir .../stage --out-dir .../dist --json` | round-trip PASS, 9-CDHash parity, 0 privacy findings |
