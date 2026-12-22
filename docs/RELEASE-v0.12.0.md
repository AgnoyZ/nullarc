# NullArc v0.12.0 Release Notes (Waves 10–14E — Native Metal Closure, Native PMF & Telemetry)

> **Status: RELEASE-PREP — merged `main` offline + live 780M acceptance complete; NOT merged, NOT tagged, NOT published.**
> This document accompanies the release-prep PR branch `AgnoyZ/release-v0.12.0` based on
> `origin/main` `4c3ab7fdd96f16b5fa08d701b2cbf39fe2d68ec4` (PR #204, Waves 10–14E). Final `v0.12.0`
> PR merge, git tag creation, and GitHub Release publication remain **pending explicit owner
> sign-off**. Nothing in this document authorizes live EFI, AuxKC, NVRAM, SIP, AMFI, kext, or
> GPU/VCN mutations.
>
> All live-observed values below were recorded from the actual owner-approved Radeon 780M
> (`gfx1103`, macOS Tahoe 26 x86_64) Wave 14E Stage S2B post-reboot acceptance run
> (`2026-12-23 01:20:55–01:27 +0800`, boot `2026-12-23 01:15:21 +0800`) and the earlier Wave
> 13B/14B/14C/14D Stage S2/S2B reports; none were inferred from offline tests or fabricated.
> Offline gates and synthetic fixtures never authorize a hardware acceptance claim. Honest
> limitations and no-entry results are recorded verbatim in §8.

---

## 1. What Shipped in Waves 10–14E (PRs #182–#204)

`v0.12.0` rolls up Waves 10–14E (PRs `#182`–`#204`), all merged on `origin/main`
`4c3ab7fdd96f16b5fa08d701b2cbf39fe2d68ec4` and live-verified on the Radeon 780M (`gfx1103`) with
**all 7 fault counters + `debug.phx_vcn_gpuvm_faults` = 0 across 21/21 checkpoints** and
`nullarc_health_check.py --strict` **8/8 PASS (0 WARN, 0 FAIL)**.

| PR | Lane | Scope |
|---|---|---|
| `#182` | **W10-NM3 (Item 233)** | Stage 3 AIR→NIR Graphics ABI v2 multi-buffer / inline-scalar / multi-texture binding layout (`nvmtl_air_nir_gfx_layout.{h,c}`), Function Constants structured table wiring, and persistent GFX11 ISA cache keyed with the FC digest. Dylib ABI unchanged (exact 6 exports / 3 `/usr/lib` deps). |
| `#183` | **W10-NM2 (Item 232)** | Unified native bus TAKEOVER blit/sync closure: ObjC descriptors + bridge for `copyFromBuffer:toTexture:`, `copyFromTexture:toBuffer:`, `copyFromTexture:toTexture:`, `generateMipmapsForTexture:`, `synchronizeResource:`; TAKEOVER commit/EOP retirement with RADV abandonment; windowed `CAMetalLayer` present probe. |
| `#184` | **W10-NM1 (Item 231)** | Native Render G2 multi-pipeline & per-draw dynamic state deltas (`viewport`, `scissor`, `cullMode`, `winding`, `depthStencilState`, stencil refs, blend/write mask), multi-slot buffers `0..7` with `setVertexBytes:`/`setFragmentBytes:` native VMID-B backing, and `MTLVertexDescriptor` (`[[stage_in]]`) capture. |
| `#185` | **W11-NM1 (Item 235)** | SurfaceShare export lifecycle & 64-entry kernel cap saturation fix: consumer-only export policy (no global fan-out to non-publishing apps, no eager read-only sampled exports), stale-binding geometry re-export, lifecycle counters (`exports`/`releases`/`live`/`peak_live`). |
| `#186` | **W11-NM2 (Item 236)** | Submit-capable shared VMID-B unified bus transport (`NVMTL_NATIVE_BUS_OBJC_TRANSPORT_VMIDB_SHARED = 6`) on the existing `g_native_phxn` connection: dedicated GFX/COMPUTE contexts, disjoint bus BO VA window, safe host `setSignaledValue:` + `sync_mem_cpu` writeback, EOP cache-flush signal encoding. |
| `#187` | **W11-NM3 (Item 237)** | G2 PS AIR→NIR compile fix (`air.arg_unused` gating for `ps_uses_frag_coord`/`front_face`/`sample_mask_in`), opt-in 64 KiB-aligned VMID-B backing for G2 depth & 4x MSAA color, diagnostic `g2_last_error` propagation, and `NVMTL_RENDER_G2_LOG=1` (exact `1`, default OFF). |
| `#188` | **W12-NM1 (Item 239)** | `VMIDB_SHARED` TAKEOVER GPU hang root cause & fix: blit ops no longer fall into the unverified compute-blitz `DISPATCH_DIRECT` plan on the MEC — CP-DMA-only row-copy fix for B2T/T2B/T2T, headless present gate, and success evidence. |
| `#189` | **W12-NM2** | G2 depth/stencil clear via host-mapped `fill_native` plane fill, `TILE_STENCIL_DISABLE` parity (HTILE off), and MSAA resolve fail-closed while the depth/stencil layout audit continued. |
| `#190` | **Tools (Item 242)** | Remove duplicate `timeout_s=600` in the `security-sdma6-gfxoff-soak` CI suite descriptor. |
| `#191` | **W13-NM2 (Item 244)** | Windowed first-frame present attach fix: AppKit `NSApp` window/`NSView` layer-tree classification for the first frame before a runloop turn, commit-time re-check, and no process-wide false positives for offscreen layers. |
| `#192` | **W13-NM1 (Item 243)** | G2 depth/stencil deep root cause & fix: normal-render `DB_RENDER_CONTROL` (`0x60`, never the GFX11 clear-pass enable bits), host plane clear fail-closed (`UNSUPPORTED_CLEAR` instead of drawing against an uninitialised plane), `PA_SC_MODE_CNTL_0 = 0x22`, `TILE_STENCIL_DISABLE = 0`. |
| `#193` | **W13-PMF (Item 245)** | Runtime native ACPI PMF guard (`VPC0.DYTC` + `ALIB 0x0C`) in `PhxCPPC.kext 1.0.4` and resident `phx-power-tune --watch` with persistence/bounds/cooldown fail-closed contract. |
| `#194` / `#195` | **Reverted** | Experimental `NullArcStatus.app` port (Item 247) was reverted (Item 251 prefers native driver telemetry); no trace ships in `v0.12.0`. |
| `#196` | **W13c-PMF (Item 248)** | `PhxCPPC 1.0.4` cached `debug.phx_pmf_dytc_status` (5000 ms TTL) and load-gated `phx-power-tune --watch` heals (no idle false heals). |
| `#197` | **W14-NM2 (Item 250)** | Multi-frame windowed `CAMetalLayer` native present & dynamic resize (`nvmtl_present_drawable_pool.{h,c}`, exact drawable identity key, monotonic fence sequence), unified-bus 4-stage E2E (Compute P3 → Render G2 → CP-DMA Blit → Windowed Present with MTLEvent sync), default-OFF per-app `native_optin` gate, and structured exit telemetry (`NVMTL_TELEMETRY_SUMMARY=1|json`). |
| `#198` | **Telemetry (Item 251)** | Native macOS telemetry interfaces: `PhxAccel 0.3` (`"In use system memory"`, `iogpu.wired_limit_mb`, per-process `AppUsage`/`accumulatedGPUTime` + `IOUserClientCreator`), `SMCPhxSensor` `PCPG`/`PG0R` as 4-byte `flt ` + GPU temperature sanitization for unmodified Stats.app / Activity Monitor / iStat Menus. |
| `#199` | **W14-NM1 (Item 249)** | G2 expanded color formats (`BGRA8Unorm_sRGB`, `R8Unorm`, `RG8Unorm`, `RGBA16F`/`RGBA32F` round mode), `MTLPixelFormatDepth16Unorm`, indexed U16/U32 + `baseVertex`/`baseInstance`, instanced draws, same-command-buffer G2→G2 render-to-texture with feedback-loop rejection, and the first (later superseded) native 4x MSAA resolve attempt. |
| `#200` | **SMCPhxSensor (Item 252)** | Read-only ThinkBook EC fan RPM keys (`FNum`, `F0Ac`/`F1Ac`, `F0*`/`F1*` descriptors/limits, all `SMC_KEY_ATTRIBUTE_READ` only, 0 `wrmsr`), polled via `\_SB.GZFD.WMAE` on a dedicated `IOWorkLoop`; 11 existing CPU/GPU keys preserved. |
| `#201` | **SMCPhxSensor 1.2.1 (Item 255)** | 4-byte IEEE-754 `flt ` `PCPG`/`PG0R` (`valueWithFlt`, exact mW parity) and stable `FNum = 2` at 0 RPM (channel-validity topology, independent of speed). |
| `#202` | **W14C (Item 254)** | Fail-closed native G2 4x MSAA resolve (`NVMTL_G2_REJECT_MSAA_UNSUPPORTED`; `NVMTL_G2_FB_UNSUPPORTED_RESOLVE = 0x800`, `NVMTL_G2_FB_UNSUPPORTED_MSAA = 0x400`), 1x-only G2 validator, and shared `shadow-diff[g2]` color0 span/size validation (fixes the live Stage S2-3b ring hang). |
| `#203` | **W14D (Item 257)** | Host-backed IOSurface unified-bus present gate (`PASSTHROUGH` for unbacked drawables, VMID-B lease pinned on the command buffer), multiframe 32-byte vertex `attributeStride`, IOSurface offscreen target + host-backed texture bus blit, compute-vs-G2 candidate gating, spurious bus-fallback cleanup, and windowed teardown pump. |
| `#204` | **W14E (Item 259)** | Content-addressed 256-slot shader ISA registration pool with exact `memcmp()` dedup/reuse (zero new BO/slot on steady-state re-registration), `nvmtl_native_async_stats` `shaders_registered`/`shader_reuse_hits`, and process-exit SurfaceShare closure `nvmtl_surf_share_release_all_for_exit()` before `NVMTL_TELEMETRY_SUMMARY tag=exit`. |

---

## 2. Verified 780M Live Stack (`0` GPU / Display / VCN Faults)

Verified on **ThinkBook 16 G6+ AHP** (AMD Ryzen 7 8845H, Radeon 780M / RDNA 3 `gfx1103`,
2560×1600 120 Hz eDP, macOS 26 x86_64), strict AMFI via `NMTrust.kext` + `NMTrustList.kext`,
minimal runtime SIP `0x803`, zero-`phxdebug=1` in-kernel boot. Stage S2B report:
`/Users/Shared/nullarc-wave14e-stage-20261223/STAGE-S2-ACCEPTANCE.md`
(`2026-12-23 01:20:55–01:27 +0800`; rollback backup intact at
`/private/var/db/nullarc-wave14e-20261223/rollback-wave14e.sh`, dry-run `rc=0`).

### 2.1 Gate S2-0 — Boot / AMFI / Trust / Identity / Health Check (`PASS`)

- **Kernel (`PhxBringup.kext`):** UUID **`3D16E706-5862-353A-A7DF-1F43353C160E`**, CDHash
  `4da3c2f5084a3679e49dd2691d0409754781272b`, SHA-256
  `45ece1382692e0cded391ada41418536f3b1a0ff1170ca948ab2ade004606ed0`, `phx-build=36`
  (`kKextBuild=36` invariant preserved), `phx-boot-state=2`, `phx-startup=31`, `phx-debug=No`,
  `phx-vcn-fw=True`; **139/256 OIDs live** (unchanged from `v0.11.0`, no `PhxBringup` rebuild).
- **Sysctl inventory:** 7 PM power-limit/STAPM rows, 5 SMU13 throttler diagnostic rows, 5
  `debug.phx_wait_timeout_last_*` rows, `debug.phx_vcn_gpuvm=1`.
- **User-space identity:** `NVMTLDriver` UUID **`6730A68A-AA65-3AC0-89A5-A316AB4ADC8A`**,
  CDHash **`0d46e050e429863ae7f3ca7d9c9a997cbddcf7ec`**, SHA-256
  `2d0f0d0621a1b7bd65b099c60d2797f0022740fd9b2cc0912c15419d59776fed`, inode `21065115`;
  `libnullarc_air_nir.dylib` UUID **`CEFD4E77-C112-36D8-B2CA-9357EADCE2C8`**, CDHash
  **`c619f884a97abd8edd15737d747fb08674f1eee4`**, SHA-256
  `67ee7bb107ae0efab0a40d9f30ca8bdd22340f3dcca9f957006aaf4912d12b7e` (real and alias inode
  `19769889`), Graphics ABI v2, exact 6 exports / 3 `/usr/lib` deps; `nvrm610.conf` inode
  `7384478` (9 knobs, Wave32 interlock intact); `app-profiles.conf` inode `14954851`
  (3 profiles / 19 rules); `local.nullarc.phx-power-tune.conf` inode `8075462`.
- **AMFI / SIP / Trust / AuxKC:** SIP `0x803`; `boot-args` contains zero `phxdebug=1`;
  `debug.nmtrust_hashes=9`, `debug.nmtrust_elsewhere=0`, `debug.nmtrust_routed=2`,
  `debug.nmtrust_allowed=210`; AuxKC exact **5 bundle IDs** (`AppleMobileDevice`,
  `HighPointIOP`, `HighPointRR`, `PhxAccel`, `NMTrustList`); `NMTrustList.kext` bundle CDHash
  **`a263d17ecb4d0fe60f8864bf71b44b7bcac91ab9`** (9 unique CDHashes over 11 trust images,
  inode `21065117`, `Info.plist` SHA-256
  `384c95fa6f9753f60c6e3df785d7033de6a47aa21716cdef17b2a8e41322a9df`).
- **Loaded kexts:** `NMTrust 1.0.0 E5E800F4`, `SMCPhxSensor 1.2.1 C2B91AF3`,
  `PhxCPPC 1.0.4 ECE7997D`, `PhxBringup 1.0.0 3D16E706`, `PhxAccel 0.3 FCEA4C07`.
- **Health / faults:** `tools/nullarc_health_check.py --strict` **8/8 PASS (0 WARN, 0 FAIL)**
  both in Gate S2-0 and final Gate S2-3; **all 7 fault counters + `debug.phx_vcn_gpuvm_faults`
  = 0 across 21/21 fault-gate checkpoints**; zero panics/hangs/resets; `WindowServer` PID **`204`**
  stable across all gates; `disk0s1` `Mounted: No`; `nvram phxfb-boot=1`;
  `/Users/Shared/gpu/phxzc-off` absent; worktree clean at `4c3ab7fd`.

---

## 3. Native Metal Milestones (Waves 10–14E)

### 3.1 W14-NM2 — 60-Frame Sustained Native Render + Windowed Present (`PASS`)

`metal_native_multiframe_e2e_probe` Case A (full W14-NM2 opt-in env, `rc=0`, fault gate clean):

```text
metal_native_multiframe_e2e_probe: MODE=live case=A frames=60 present_requests=60 present_ok=60
  sampled_readback=7/7 expected_present_native_ok=60 expected_radv_fallbacks=0
  expected_surfshare_peak_live<=8 expected_surfshare_live_end=0 teardown_pumped=1
  elapsed_ms=515.889 gpu_calls=60 state=ok

NVMTL_NATIVE_BUS_SUMMARY tag=exit transport_source=6 bus_takeover_commits=0
  bus_takeover_fallbacks=0 submits_fail_transport=0 bus_blit_b2t_ops=0 bus_blit_t2b_ops=0
  bus_blit_t2t_ops=0 bus_blit_mipmap_ops=0 bus_blit_sync_ops=0
NVMTL_TELEMETRY_SUMMARY tag=exit g2_native_draws=60 g2_radv_fallbacks=0
  air_nir_compute_hits=0 air_nir_graphics_hits=120 bus_takeover_commits=0
  bus_takeover_fallbacks=0 present_native_attempts=60 present_native_ok=60
  present_headless_rejects=0 present_radv_fallbacks=0 surfshare_exports=3
  surfshare_releases=3 surfshare_live_end=0 surfshare_peak_live=3
```

- **`60/60` native G2 draws**, **`0` RADV fallbacks**, **`present_native_attempts=60` /
  `present_native_ok=60`**, `present_headless_rejects=0`, `present_radv_fallbacks=0`.
- **`air_nir_graphics_hits=120`** (VS + PS × 60 frames) with **0 `mask=0x100` refusals and 0
  `fallback err=register_isa` lines** (Wave 14D had 28 `mask=0x100` frame-33 exhaustion refusals).
- **Content-addressed 256-slot shader ISA pool** (PR #204): FNV-1a 64-bit hash + exact
  `memcmp()` dedup/reuse in `nvmtl_native_async_register_shader()`; steady-state VS+PS
  re-registration consumes 2 slots total (verified over 200+ registrations), capacity raised
  `64 → 256` distinct ISAs, overlap-free fail-closed at capacity.
- **`surfshare_live_end=0`** (`3/3` releases/exports, `peak_live=3 ≤ 8`).

### 3.2 W14-NM2 — Dynamic Resize `256 → 384 → 128` (`PASS`)

```text
metal_native_multiframe_e2e_probe: MODE=live case=B sizes=256x256,384x256,128x128 resizes=2
  frames=30 frames_each=10 readback_ok=6/6 stale_surfshare_entries_expected=0
  expected_surfshare_live_end=0 teardown_pumped=1 gpu_calls=30 state=ok

NVMTL_TELEMETRY_SUMMARY tag=exit g2_native_draws=30 g2_radv_fallbacks=0
  air_nir_compute_hits=0 air_nir_graphics_hits=60 bus_takeover_commits=0
  bus_takeover_fallbacks=0 present_native_attempts=30 present_native_ok=30
  present_headless_rejects=0 present_radv_fallbacks=0 surfshare_exports=9
  surfshare_releases=9 surfshare_live_end=0 surfshare_peak_live=3
```

- **`30/30` native draws**, **`0` RADV fallbacks**, `present_native_ok=30/30`, **`readback_ok=6/6`**
  (corrected `(resizes + 1) * 2` denominator; Wave 14D printed `6/5` for the same 6 readbacks),
  **`surfshare_releases=9` / `surfshare_exports=9`**, `live_end=0`, zero stale entries.
- Exact drawable identity key `(surface_id, plane, width, height, bytes_per_row, gpu_va,
  length, share_cookie, format, tiling)` retires stale slots on geometry/cookie/VA change.

### 3.3 W14-NM2 — 4-Stage Compute → Render → CP-DMA Blit → Windowed Present (`PASS`, KV + JSON)

```text
metal_native_multiframe_e2e_probe: MODE=live case=C
  stages=compute_p3,render_g2,cp_dma_blit,windowed_native_present sync=MTLEvent_signal_wait
  compute_stage_ok=1 render_stage_ok=1 blit_stage_ok=1 present_stage_ok=1 exact=1/1
  expected_stages_native=4 expected_radv_fallbacks=0 expected_bus_takeover_fallbacks=0
  teardown_pumped=1 gpu_calls=4 state=ok

NVMTL_NATIVE_BUS_SUMMARY tag=exit transport_source=6 bus_takeover_commits=2
  bus_takeover_fallbacks=0 submits_fail_transport=0 bus_blit_b2t_ops=0 bus_blit_t2b_ops=0
  bus_blit_t2t_ops=1 bus_blit_mipmap_ops=0 bus_blit_sync_ops=0
NVMTL_TELEMETRY_SUMMARY tag=exit g2_native_draws=1 g2_radv_fallbacks=0
  air_nir_compute_hits=1 air_nir_graphics_hits=2 bus_takeover_commits=2
  bus_takeover_fallbacks=0 present_native_attempts=1 present_native_ok=1
  present_headless_rejects=0 present_radv_fallbacks=0 surfshare_exports=2
  surfshare_releases=2 surfshare_live_end=0 surfshare_peak_live=2
```

- Both **KV and JSON** telemetry runs are byte-identical in counters: stages **`1/1/1/1`**,
  **`exact=1/1`**, `air_nir_compute_hits=1`, `g2_native_draws=1`, `air_nir_graphics_hits=2`,
  **`bus_takeover_commits=2` / `bus_takeover_fallbacks=0`**, **`bus_blit_t2t_ops=1`**,
  `present_native_attempts=1` / `present_native_ok=1`, `surfshare_exports=2` /
  `surfshare_releases=2`, `surfshare_live_end=0`.
- MTLEvent cross-stage synchronization (`signal`/`wait`) between Compute P3, Render G2, CP-DMA
  Blit and Windowed Present; a single command buffer commits COMPUTE first and GFX dependent on
  the COMPUTE submit sequence.

### 3.4 W14-NM2 — Headless Fail-Closed & Default-OFF Controls (`PASS`)

- **Case D1 (allowlisted headless under full opt-in):** `exact=1/1`, `g2_native_draws=1`,
  `g2_radv_fallbacks=0`, **`present_headless_rejects=1`**, `present_native_ok=0`,
  `present_radv_fallbacks=1`, `surfshare_exports=1` / `releases=1`, `surfshare_live_end=0`;
  log line `native present: used=0 reject_mask=0x200000 ... headless_rejects=1`.
- **Case D2 (default env):** `native_optin_active=0`, `exact=1/1`, zero `native present:` /
  `native render G2:` / export / telemetry lines, all native counters `0`.
- **Per-app opt-in gate** (`nvmtl_native_optin.h`): `NVMTL_NATIVE_APP_ALLOWLIST` exact
  executable names or `app-profiles.conf` `native_optin=1`; wildcards/blanket spellings
  (`*`, `all`, `1`, `0`) rejected fail-closed; `WindowServer`, `loginwindow`, `CoreDisplay`,
  `Dock`, `WindowManager`, `SystemUIServer` are never auto-enabled.

### 3.5 Native Render G2 — 20 Scenes / 21 Checks (`PASS`, `4096/4096` Exact)

`metal_native_render_g2_probe --live` with `NVMTL_RENDER_BACKEND=native NVMTL_RENDER_G2=1
NVMTL_RENDER_G2_AIR_NIR=1`:

| Run | Result | Key evidence |
|---|---|---|
| G2 + `NVMTL_RENDER_SHADOW_DIFF=1` | **PASS** `21/21`, `failed=0`, `pixels_each=4096` | `summary: scenes=20 checks=21 passed=21 failed=0`; all scenes `exact=4096/4096`; **17/17 `shadow-diff[g2]` lines `status=exact mismatched=0 max_delta=0`**; `msaa4x_resolve` PASS fail-closed `mask=0x800` (no hang); telemetry `g2_native_draws=26 g2_radv_fallbacks=3 air_nir_graphics_hits=36 surfshare_exports=1 surfshare_releases=1 surfshare_live_end=0` |
| G2 plain | **PASS** `21/21`, `failed=0`, `pixels_each=4096` | all scenes `exact=4096/4096`; `msaa4x_resolve` fail-closed `mask=0x800`; telemetry `g2_native_draws=27 g2_radv_fallbacks=5 air_nir_graphics_hits=38 surfshare_live_end=0`; expected refusals `mask=0x2` (combined depth/stencil), `mask=0x400` (2x MSAA), `mask=0x800` (4x MSAA + resolve) |

- **Coverage:** 13 existing checks + 8 new scenes — `depth_d16_overlap`,
  `indexed_u16_u32_draw`, `instanced_draw`, `srgb_and_rgba16f_formats`, `r8_rg8_mask_sample`,
  `multipass_rtt_same_cb`, `failclosed_depth24s8`, `failclosed_msaa2x`.
- **Formats:** `RGBA8Unorm`, `BGRA8Unorm`, `BGRA8Unorm_sRGB` (`NUMBER_SRGB` + `SWAP_ALT`),
  `RGBA16Float` / `RGBA32Float` (`ROUND_MODE=1`), `R8Unorm`, `RG8Unorm`
  (`FORCE_DST_ALPHA_1=1`), depth `Depth32Float` (`SW_64KB_Z_X`), `Depth16Unorm` (1x depth-only,
  `Z_16` + `SW_64KB_Z_X`, 16-bit host plane clear), `Stencil8`+MRT (`D32F_S8`, dual RT,
  `TILE_STENCIL_DISABLE=0`), combined unsplit depth/stencil / `Depth24Unorm_Stencil8` / 4x MSAA
  fail-closed.
- **Draw paths:** indexed UInt16/UInt32 with `baseVertex`/`baseInstance` (`PKT3_DRAW_INDEX_2`,
  `VGT_INDEX_TYPE`, `GE_INDX_OFFSET`), instanced (`PKT3_NUM_INSTANCES` + `[[instance_id]]`),
  multi-pipeline state deltas, `MTLVertexDescriptor` `UChar4` stage-in, same-CB G2→G2 RTT
  (RGBA16F offscreen Pass A sampled in Pass B) with feedback-loop rejection and PWS/ACQUIRE_MEM
  inter-pass barrier.
- **4x MSAA honestly fail-closed:** GFX11 has no FMASK/CMASK; MSAA color is a tiled addrlib
  surface (`SW_64KB_R_X`/`S_X`/`D_X` + `SQ_RSRC_IMG_2D_MSAA` T#) that linear G2 does not yet
  model. G2 rejects every MSAA pass before shader compile/ISA registration/Set-0 work
  (`NVMTL_G2_REJECT_MSAA_UNSUPPORTED`): 4x + resolve → `mask=0x800`, other MSAA → `mask=0x400`,
  falling back to RADV which passes `4096/4096` with 0 faults. The Wave 14B shadow-diff
  BO/plane under-allocation that caused the Stage S2-3b ring hang is fixed via
  `nvmtl_g2_runtime_capture_color0_shadow_span()` + `shadow_bytes >= span` validation.
- **Present probe:** headless `exact=4096/4096`, `present_contract=headless_radv_fallback`;
  windowed `exact=4096/4096`, `present_contract=windowed_native`, `present_native_ok=1`,
  `present_radv_fallbacks=0`, `surfshare_exports=1` / `releases=1`, `surfshare_live_end=0` in
  both modes.

### 3.6 SurfaceShare 64-Slot Lifecycle & Process-Exit Closure (`PASS`)

- W11-NM1 (PR #185) eliminated the device-wide 64-entry `phx::mm::kShareMaxEntries` saturation:
  consumer-only export (no global `NVMTL_PHX_SURFSHARE` fan-out to non-publishing apps, no eager
  read-only sampled exports), stale-binding geometry re-export, and lifecycle counters.
- W14-NM2 (PR #197) added the bounded per-drawable pool (`NVMTL_PRESENT_POOL_MAX_SLOTS = 8`,
  LRU eviction, `retire_surface()` on texture dealloc, `retire_all()` on device teardown) and
  monotonic fence sequences.
- W14E (PR #204) added `unsigned nvmtl_surf_share_release_all_for_exit(void)`: snapshots every
  live binding for the current `(connection, epoch)`, clears the binding table before issuing
  `phx_ss_release()`, is idempotent and double-release-safe, and runs inside
  `nvmtl_native_telemetry_atexit()` (dead-reclaim → present-pool teardown → release-all → emit)
  before `NVMTL_TELEMETRY_SUMMARY tag=exit`.
- Live result: **`surfshare_live_end=0` with `releases == exports`** in Case A (`3/3`), Case B
  (`9/9`), Case C KV/JSON (`2/2`), Case D1 (`1/1`), and both `metal_native_present_probe` modes
  (`1/1`) — previously `3/3/1/1/1` and present-probe `1`.

### 3.7 Unified Native Bus `VMIDB_SHARED` TAKEOVER (`PASS`, 0-Hang Verified)

- `metal_native_bus_takeover_probe` (`NVMTL_BACKEND=native NVMTL_NATIVE_BUS_TAKEOVER=1`):
  `takeover_mode=native_takeover expected_contract=native_bus_takeover dst_ok=1 tex_ok=1
  tex2_ok=1 readback_ok=1 blit_ops=6 sync_ops=2 state=ok`; telemetry `bus_takeover_commits=2
  bus_takeover_fallbacks=0 submits_fail_transport=0 bus_blit_b2t_ops=1 bus_blit_t2b_ops=1
  bus_blit_t2t_ops=1 bus_blit_sync_ops=3 surfshare_live_end=0`.
- W11-NM2 (PR #186) made the shared VMID-B connection submit-capable; W12-NM1 (PR #188) fixed
  the hang root cause by routing every blit op through the verified CP-DMA path (never the
  unverified compute-blitz `DISPATCH_DIRECT` plan on the MEC); W13-NM2 (PR #191) fixed the
  first-frame windowed present attach classification; W14D (PR #203) accepted host-backed
  IOSurface drawables/textures on the bus with VMID-B leases pinned on the command buffer.
- `metal_native_compute_p3_probe` (native compute P3 + Wave32): `workloads=4 passed=4 failed=0`,
  all four workloads `max_abs_err=0`, telemetry `air_nir_compute_hits=1
  bus_takeover_commits=1 bus_takeover_fallbacks=0 surfshare_live_end=0`.

### 3.8 Stage 3 AIR→NIR Graphics ABI v2 (`libnullarc_air_nir.dylib CEFD4E77`)

- Graphics ABI v2 with **multi-buffer (`n_buffers ≤ 8`), inline scalar (`n_scalars ≤ 8`), and
  multi-texture/sampler (`≤ 32` slots) layout** validated deterministically by
  `nvmtl_air_nir_gfx_layout_validate()`; direct USER_DATA and argument-table layouts;
  GFX11 NGG-VS/PS invariants (`s[0:1]` ring offsets, `SPI_PS_INPUT_ENA/ADDR`, `GE_PC_ALLOC`,
  split PWS + 64-bit EOP fence, `SPI_BARYC_CNTL`/`DB_SHADER_CONTROL` parity).
- **Function Constants** structured table + persistent GFX11 disk ISA cache keyed with the FC
  digest (W10-NM3, PR #182); PS `air.arg_unused` gating fixed (W11-NM3, PR #187).
- Dylib identity unchanged contract: exact **6 exports** (`_nullarc_air_nir_abi_version`,
  `_nullarc_air_nir_compile`, `_nullarc_air_nir_result_free`,
  `_nullarc_air_nir_graphics_abi_version`, `_nullarc_air_nir_compile_graphics`,
  `_nullarc_air_nir_free_graphics_result`), exact **3 `/usr/lib` deps** (`libSystem.B.dylib`,
  `libc++.1.dylib`, `libz.1.dylib`), install name `@rpath/libnullarc_air_nir.dylib`.
- Live: `air_nir_graphics_hits=120` in Case A, `30` frames in Case B, `1` compute + `2` graphics
  hits in Case C, `36`/`38` graphics hits in the 20-scene G2 probe — all failing closed to RADV
  on any unsupported feature.

---

## 4. System / Power / Telemetry Milestones

### 4.1 Runtime Native ACPI PMF (`PhxCPPC 1.0.4 ECE7997D` + Load-Gated `phx-power-tune --watch`)

- **PR #193 (Item 245):** native ACPI PMF guard in `PhxCPPC.kext` over `VPC0.DYTC` + `ALIB 0x0C`;
  write contract (1000 ms cooldown → `EBUSY`, bounds `[15000, 50000]` mW → `EINVAL` +
  `rejected++`), never `EAGAIN`; resident `phx-power-tune --watch` with fail-closed persistence
  and rollback.
- **PR #196 (Item 248):** `PhxCPPC 1.0.4` caches `debug.phx_pmf_dytc_status` with a 5000 ms TTL;
  live 5-call latency **9.955 / 4.117 / 5.406 / 3.768 / 3.701 ms** (**3.7–9.96 ms**, all
  `<< 50 ms`) vs Wave 13B live ACPI query **0.27–3.63 s** under load; value constant
  `2225409` (`0x21F601`), `dytc_mode=65537`, `dytc_ver=2225410`.
- Load-gated watch live idle sample (`t=0 s` / `t=15 s`): `phx_pmf_applies=0`, `cppc_max=160`,
  `stapm_cur_mw=50`, `throttler=0`, all idle events logged
  `low STAPM at idle ignored (... < load_min=25000mW); no heal`; **0 `EC anomaly confirmed`**,
  **0 `PMF DYTC DUAP reassert`** — **0 idle false heals**.
- Honest PMF boundary (Wave 13B): `ALIB(0x0C)=45000` is accepted at the ACPI layer
  (`applies++`, `errors=0`, `disarmed=0`) but the ThinkBook EC/PMFW independently oscillates
  `StapmCurrentLimit` under load, so the OS guard is not a hard `≥ 35 W` guarantee; the 3-strike
  backoff (`cppc_max=130`) and recovery (`≥ 40 W → 160`) remain fail-closed.

### 4.2 Native macOS Telemetry (`PhxAccel 0.3 FCEA4C07` + `SMCPhxSensor 1.2.1 C2B91AF3`)

- **PR #198 (Item 251):**
  - `PhxAccel.kext 0.3`: `PerformanceStatistics["In use system memory"]` (active VRAM bytes),
    top-level read-only `iogpu.wired_limit_mb` (`4096` MiB on the 780M, derived from the
    PhxBringup VRAM total), `NMXTelemetrySubmitter` `AppUsage` array with monotonic
    `accumulatedGPUTime` (64-bit ns) and `IOUserClientCreator = "pid <pid>, <name>"` — 25 submitter
    entries observed live (e.g. `pid 204, WindowServer`, `Orca Helper`, `Stats`).
  - `SMCPhxSensor.kext`: `PCPG`/`PG0R` 4-byte IEEE-754 `flt ` (`valueWithFlt`), GPU temperature
    `TG0D`/`TG0P`/`TG0D/TG0P` `sp78` sanitized to `[0, 120] °C`; CPU keys unchanged
    (`PCPC`/`PCPT`/`PSTR` `sp96`, `TC0D`/`TC0E`/`TC0F`/`TC0P` `sp78`); strict **0 `wrmsr`**.
- **PR #200 (Item 252):** `SMCPhxSensor 1.2.0` read-only ThinkBook EC fan keys polled via
  `\_SB.GZFD.WMAE` on a dedicated `IOWorkLoop` (2000 ms): `FNum`, `F0Ac`/`F1Ac` (`fpe2`,
  sanitized/clamped `[0, 10000]` RPM), `F0ID`/`F1ID` (`{fds`, `CPU Fan` / `System Fan`),
  `F0Md`/`F1Md` (`0` = automatic), static `Mn/Mx/Sf/Tg` = 0 (EC exposes no limits; nothing
  fabricated). All fan keys are `SMC_KEY_ATTRIBUTE_READ` only — there is no fan-control path.
- **PR #201 (Item 255):** `SMCPhxSensor 1.2.1` fixes the Wave 14B finding (`PCPG`/`PG0R`
  advertised `dataSize=2`): 4-byte `flt ` raw bytes now match live mW exactly —

  | Sample | Key | `dataSize` | `type` | Raw bytes | Decoded LE float32 | `debug.phx_smc_gpu_mw` | Parity |
  |---|---|---:|---|---|---:|---:|---|
  | `01:26:19` | `PCPG` / `PG0R` | `4` | `flt ` | `448bcc3f` | `1.598000 W` | `1598 mW` | exact |
  | `01:26:21` | `PCPG` / `PG0R` | `4` | `flt ` | `42603540` | `2.834000 W` | `2834 mW` | exact |
  | `01:26:23` | `PCPG` / `PG0R` | `4` | `flt ` | `46b61d41` | `9.857000 W` | `9857 mW` | exact |

  Fan keys at idle (fans stopped): `FNum` `ui8 ` raw `02` → **`2`** (stable at 0 RPM),
  `F0Ac`/`F1Ac` `fpe2` raw `0000` → `0.00` (matches `debug.phx_smc_fan0_rpm=0` / `fan1_rpm=0`),
  `F0ID`/`F1ID` decode `CPU Fan` / `System Fan`; `fan_errors=0`.
- **Zero-patch third-party apps:** unmodified official **Stats.app 3.1.5** (PID 2573) ran with 0
  SMC/IOKit/AppleSMC errors and read `PCPG`/`PG0R` by advertised type; macOS **Activity Monitor**
  and **iStat Menus** interfaces are served by the same standard keys — no app patches, no
  helper injection, no `AMFIPass`/AMFI weakening.

---

## 5. Live-Verified Binary Identities (`v0.12.0` Package)

### 5.1 Staged Release Inventory (16 signed Mach-O; matches `MANIFEST.txt`)

| Component | Mach-O UUID | CDHash (20B SHA-256) | Size (bytes) | Notes |
|---|---|---|---|---:|
| `PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` | `6730A68A-AA65-3AC0-89A5-A316AB4ADC8A` | `0d46e050e429863ae7f3ca7d9c9a997cbddcf7ec` | 2,781,392 | Wave 14E Native Metal closure; SHA-256 `2d0f0d0621a1b7bd65b099c60d2797f0022740fd9b2cc0912c15419d59776fed` |
| `.../Contents/MacOS/libnvmtl_translate.dylib` | `0B6419BA-D4DF-314D-8DEF-76353CA75FCA` | `931f1cfe65e080cc0e168db409ae659f97db40b7` | 14,669,600 | 19-export translator ABI; SHA-256 `620d20749a296be50e2481cc10e62b24197798ed9c6d1a5cfcc6d8e5f6803181` |
| `.../Contents/MacOS/libnmxvt.dylib` = `libnvencvt.dylib` = `PhxGPU/nvmtl/libphxvcnvt.dylib` | `23C46695-70CB-3B71-8FE5-B2B5465F5C1B` | `e29a90fe7135528213861a4d5a4f3eb6e76a23e4` | 626,480 | 18 exports incl. `_PhxVcnVtCreateInstance`; 3 images → 1 CDHash; SHA-256 `6a0add619f563c4cfb8df8448fa690e5026b98c44f27203e3dd05ab1fac81a82` |
| `.../Contents/MacOS/air-runtime/libLLVM.dylib` | `5A4BA5B9-8C96-3773-AEF4-E91B8AC7A708` | `cc6e91c737330392ed8e5c111495866d2b4975c4` | 145,815,248 | SHA-256 `c8f4db33ebf63a2e691690435b4a8bf470c0f307b10a09a0c8c58930f0dc499d` |
| `.../Contents/MacOS/air-runtime/libzstd.1.dylib` | `A349ACD6-7693-3C78-B0E9-5B6950599D4F` | `eb0b2195688537171afec10e8442b0beca54f516` | 748,320 | SHA-256 `261ca1b875b5f4bbc6b01d405cabc61d9ad9988f0aaab59e420f5b14ec94a0e3` |
| `PhxGPU/nvmtl/libvulkan.1.4.362.dylib` | `FD3F9488-8D71-3BF6-83D9-D08A42E1A601` | `76382ae84de9b3f51308d889e47f38c6d50ede2f` | 604,064 | SHA-256 `dc81d04917bd1aad88b2ec150ff3150f44dd24b786b227874492aae62e7c9c6e` |
| `PhxGPU/nvmtl/libvulkan_radeon.dylib` | `CA6BCA4B-CA86-3416-B696-9283FE158C6C` | `8b3c737ffbab111c3f9c95ba81c14a5f0c985219` | 20,875,408 | SHA-256 `4725e09eb36657ac9494e4d51f33993ca3ebb94c454b5cfa22fa6f7328f2b7ef` |
| `PhxGPU/nvmtl/libnullarc_air_nir.dylib` | `CEFD4E77-C112-36D8-B2CA-9357EADCE2C8` | `c619f884a97abd8edd15737d747fb08674f1eee4` | 14,399,088 | Graphics ABI v2, exact 6 exports / 3 `/usr/lib` deps; SHA-256 `67ee7bb107ae0efab0a40d9f30ca8bdd22340f3dcca9f957006aaf4912d12b7e` |
| `Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle/.../PhxVcnVideoDecoder` | `65EF6591-E6A4-34AD-85DD-211F13359EE2` | `ed3251db5b7808d59254887acfb0166a6d5e67c0` | 36,480 | exact 5 clear codecs (`avc1`, `avc3`, `hvc1`, `hev1`, `av01`), 0 DRM; SHA-256 `342c08bd6b8d915899fbf36eaeea11a0027d1b471c62a038286974a66a42db63` |
| `EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup` | `3D16E706-5862-353A-A7DF-1F43353C160E` | `4da3c2f5084a3679e49dd2691d0409754781272b` | 338,512 | `kKextBuild=36`, `oids[256]`; SHA-256 `45ece1382692e0cded391ada41418536f3b1a0ff1170ca948ab2ade004606ed0` |
| `EFI/OC/Kexts/NMTrust.kext/Contents/MacOS/NMTrust` | `E5E800F4-1D9D-3636-95B5-68C2C8EA5672` | `6f22d134bc08eac32e8aee1b26fa7c7264693cb4` | 55,056 | SHA-256 `25616cb63c24c60fd3c5670db77d679acf7317160f71401c05f03c2620683c9b` |
| `EFI/OC/Kexts/SMCPhxSensor.kext/Contents/MacOS/SMCPhxSensor` | `C2B91AF3-E3A0-359F-AEF8-24EC9407E111` | `e8ac477722798dab5038af1c88eabb3aa173ff17` | 72,048 | `1.2.1`; 26 read-only keys (11 CPU/GPU + 15 fan), 0 `wrmsr`; SHA-256 `fd81cfe39e1515c022e1d2185710d01f9f8333095001e66a3dd32929f2284588` |
| `Library/Extensions/PhxAccel.kext/Contents/MacOS/PhxAccel` | `FCEA4C07-DF00-3FBA-A413-DA185D5A2090` | `196f1e339fc85ab288d45f8ed5dd7fa5437ffdc7` | 574,384 | `0.3`; IOAccelerator VRAM / `AppUsage` / `iogpu.wired_limit_mb`; SHA-256 `6483a9dc02f29b3909075d48828553ccefdc4028017e3500b91d5e54e42fc294` |
| `gpu/phxctl/phx_boot_bringup` | `EA9EDA32-0D36-3558-B228-C782A77FAE91` | `aa312776f9ff1ba054640d243a25d7ee988a49af` | 32,720 | ad-hoc signed release copy; SHA-256 `cba9c46f8e992dcbaefee3671ad543507f6b8a6da4132880b85df9a5f2b9bdc9` |

**`NMTrustList.kext`** (`Library/Extensions/NMTrustList.kext`, bundle CDHash
`a263d17ecb4d0fe60f8864bf71b44b7bcac91ab9`, `Info.plist` SHA-256
`384c95fa6f9753f60c6e3df785d7033de6a47aa21716cdef17b2a8e41322a9df`) carries exactly **9
unique CDHashes across 11 trust images** (0 missing, 0 stale, 0 duplicate):

| # | CDHash (20B) | Trust image |
|---|---|---|
| 1 | `0d46e050e429863ae7f3ca7d9c9a997cbddcf7ec` | `NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` (Wave 14E `6730A68A`) |
| 2 | `931f1cfe65e080cc0e168db409ae659f97db40b7` | `NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib` |
| 3 | `e29a90fe7135528213861a4d5a4f3eb6e76a23e4` | `libnmxvt.dylib` = `libnvencvt.dylib` = `nvmtl/libphxvcnvt.dylib` |
| 4 | `cc6e91c737330392ed8e5c111495866d2b4975c4` | `NVMTLDriver.bundle/Contents/MacOS/air-runtime/libLLVM.dylib` |
| 5 | `eb0b2195688537171afec10e8442b0beca54f516` | `NVMTLDriver.bundle/Contents/MacOS/air-runtime/libzstd.1.dylib` |
| 6 | `76382ae84de9b3f51308d889e47f38c6d50ede2f` | `nvmtl/libvulkan.1.4.362.dylib` |
| 7 | `8b3c737ffbab111c3f9c95ba81c14a5f0c985219` | `nvmtl/libvulkan_radeon.dylib` |
| 8 | `c619f884a97abd8edd15737d747fb08674f1eee4` | `nvmtl/libnullarc_air_nir.dylib` (`CEFD4E77`) |
| 9 | `ed3251db5b7808d59254887acfb0166a6d5e67c0` | `PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder` |

### 5.2 Live Baseline Components Not Staged in the GPU Bundle

Matching the `v0.10.0`/`v0.11.0` release layout, the tarball ships the
`PhxCPPC` component outside the staged GPU inventory: `PhxCPPC.kext` is an owner-managed
OpenCore `EFI/OC/Kexts` kext, verified live at **`1.0.4` / UUID
`ECE7997D-762A-3F75-A707-2724A2841753` / CDHash
`65dbb82515f6c02ee484f2588ef610b6420cfbb4` / SHA-256
`f23d886fbc78a6518820ff6c1c42414ef5d52d21eed37799a1f0e47a4572af55`**, with its source in
`src/phxcppc/` and installer staging under
`/Users/Shared/nullarc-wave14b-stage-20261222/`. EFI writes remain owner-approved only.

**Other live baselines:** `SSDT-DYTC-50W.aml` SHA-256
`c689f091632e11cf307a81565b165a190eab45f7a85b9c8c85fc42dd75282d05` (425 B); `phx-vcn.sh`
SHA-256 `98a229c4318f149534fd0d98b97fac7891e1ad11f4a85616a9f3007686e6e52c` (20,394 B,
`/usr/sbin/ioreg` + quote strip); `nvrm610.conf` SHA-256
`e4b8ce8c11b3df264d7850eb127b12157c6e5c9a79684546728fa07452e8c23f`;
`app-profiles.conf` SHA-256 `a624cce8b8f8adcabdf1576973c3d3d510660ce5a7314ee035678648d45174b8`;
`radeon_icd.json` SHA-256 `810b37cbe2c8daaae552d727176fd6273ee907b8b3335c380d55327450ddde90`.

---

## 6. Release Archive & Pre-Flight

The real `v0.12.0` archive is assembled outside the repository in
`/Users/Shared/nullarc-v0.12.0-release-20261223/` (`stage/`, `dist/`) and packaged with:

```sh
nice -n 15 python3 -B tools/build_release_bundle.py --version v0.12.0 \
  --stage-dir /Users/Shared/nullarc-v0.12.0-release-20261223/stage \
  --out-dir  /Users/Shared/nullarc-v0.12.0-release-20261223/dist --json
```

- **Archive:** `nullarc-v0.12.0-macos26-x86_64.tar.gz` — **56 manifest records** (54 regular
  files + 2 symlinks: `libvulkan.1.dylib -> libvulkan.1.4.362.dylib`, `libvulkan.dylib ->
  libvulkan.1.dylib`), plus the in-tarball `MANIFEST.txt` (55 extracted regular files + 2
  symlinks). Deterministic (sorted members, normalized mtime/uid/gid).
- **Manifest schema:** `nullarc-release-manifest/2`; **kext build invariant:** `kKextBuild=36`;
  **release profile:** `v0.12.0` (inherits every `v0.9.0` Wave 7 gate — Wave 7 runbook /
  draft tokens, strict 5-codec default video bundle, optional 19-export translator ABI, Phase 15
  source gate — and adds the `SMCPhxSensor 1.2.1` 26-key fan contract: 11 telemetry + 15 fan
  keys).
- **Signed Mach-O binaries:** **16** total (**11** NMTrustList trust images + **4** kexts +
  `phx_boot_bringup`); **7** signed bundles (`PhxBringup.kext`, `NMTrust.kext`,
  `SMCPhxSensor.kext`, `PhxAccel.kext`, `PhxVcnVideoDecoder.bundle`, `NVMTLDriver.bundle`,
  `NMTrustList.kext`) — all `codesign --verify --deep --strict` `rc=0`.
- **NMTrustList.kext parity:** exact **9 unique CDHashes** matching the 11 shipped trust images,
  0 missing, 0 stale, 0 duplicates, no unlisted Mach-O under `PhxGPU/`.
- **ABI/contract gates:** `libnullarc_air_nir.dylib` exact **6 exports / 3 `/usr/lib` deps**;
  `libphxvcnvt.dylib` exact **18 exports** incl. `_PhxVcnVtCreateInstance`;
  `libnvmtl_translate.dylib` exact **19 exports** incl.
  `_nvmtl_translate_set_vertex_amplification_count`; `PhxVcnVideoDecoder.bundle` exact 5
  default codecs `avc1, avc3, hvc1, hev1, av01`, 0 DRM fourccs, no `vp09`; 4-token PCI ID match
  (`0x15bf1002`, `0x15c81002`, `0x164e1002`, `0x19001002`); `SMCPhxSensor` 26-key contract + 3
  required `OSBundleLibraries` (incl. `com.apple.iokit.IOACPIFamily`); `phxfb_bl_gamma`;
  `SSDT-DYTC-50W.aml` signature/length/checksum; `tools/recovery-rescue.sh` zero-dependency
  modes; `install/install.sh` and `install/uninstall.sh`; `kKextBuild == 36` in
  `src/phxbringup/v2/PhxV2Tables.h` and manifest header.
- **Round-trip:** full tarball extraction validated every `MANIFEST.txt` row's SHA-256/size/
  symlink and the archive SHA-256 against `SHA256SUMS.txt`; independent extraction verified
  all 16 Mach-O + 7 bundles via `codesign --verify --deep --strict`, trust parity, and
  0 privacy findings on extracted text files.

Exact archive byte size, SHA-256, `SHA256SUMS.txt` contents, and independent verification are
recorded in the external pre-flight report
`/Users/Shared/nullarc-v0.12.0-release-20261223/V0.12.0-RELEASE-PREFLIGHT.md` (and the
ready-to-use GitHub Release body `dist/GITHUB-RELEASE-NOTES.md`). Release artifacts stay
outside the repository and nothing is tagged or published.

---

## 7. Upgrade & Rollback Instructions

### 7.1 Upgrade (owner-approved, never automatic)

1. Download `nullarc-v0.12.0-macos26-x86_64.tar.gz` and `SHA256SUMS.txt`, then verify:
   ```sh
   shasum -a 256 -c SHA256SUMS.txt
   ```
2. Review `MANIFEST.txt` (every row's SHA-256 / UUID / CDHash and the 9 unique
   `NMTrustList.kext` CDHashes) and the `RELEASE_NOTES.md` inside the extracted
   `nullarc-v0.12.0-macos26-x86_64/` directory. See `docs/RELEASE-v0.12.0.md` for the
   authoritative Wave 10–14E notes.
3. Stage the new `NVMTLDriver.bundle` (`6730A68A` / `0d46e050`) + 9-CDHash `NMTrustList.kext`
   (`a263d17e`) and apply with the atomic swap flow (`tools/nullarc-ctl swap` /
   `trust-sync`, or the staged installer scripts):
   - `renamex_np(..., RENAME_SWAP)` **only**; never overwrite or `codesign` a live
     `NVMTLDriver.bundle` in place (causes WindowServer `SIGBUS`).
   - Regenerate AuxKC preserving all existing AuxKC kexts (`PhxAccel`, `NMTrustList`, plus
     the pre-existing Apple kexts — exact 5 bundle IDs on this host).
   - Keep `nvrm610.conf` written strictly in place (preserve its hardlink inode `7384478`) and
     `app-profiles.conf` unchanged (inode `14954851`).
   - `PhxBringup.kext` (`3D16E706`), `NMTrust.kext` (`E5E800F4`), `SMCPhxSensor.kext`
     (`1.2.1 C2B91AF3`), and the separately-staged `PhxCPPC.kext` (`1.0.4 ECE7997D`) belong in
     OpenCore `EFI/OC/Kexts`; EFI writes are owner-approved and out of scope for automated steps.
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
   Expected: `phx-build=36`, `phx-boot-state=2`, `phx-debug=No`, `nmtrust_hashes=9`,
   `nmtrust_elsewhere=0`, `iogpu.wired_limit_mb=4096`, `NVMTLDriver` `6730A68A` / `0d46e050…`,
   `libnullarc_air_nir` `CEFD4E77` / `c619f884…`, `SMCPhxSensor 1.2.1 C2B91AF3`,
   `PhxAccel 0.3 FCEA4C07`, `PhxCPPC 1.0.4 ECE7997D`, health **8/8 PASS**, and all 7 fault
   counters + `debug.phx_vcn_gpuvm_faults` = `0`.

### 7.2 Rollback

- **From Wave 14E to Wave 14D:**
  `/private/var/db/nullarc-wave14e-20261223/rollback-wave14e.sh --apply` (restores the backed-up
  Wave 14D `NVMTLDriver.bundle` `624AE65E` / `12d1916c…` and `NMTrustList.kext`
  `d2d0ddbc…` via atomic swap, rebuilds the 5-kext AuxKC; backup verified intact; dry-run
  `rc=0`).
- **Earlier stage rollbacks:** `/private/var/db/nullarc-wave14d-20261222/rollback-wave14d.sh`,
  `rollback-wave14c.sh`, `rollback-wave14b.sh`, and the prior Wave 13/12/11/10 rollback
  scripts stay intact in their `/private/var/db/nullarc-wave*-2026122*/` directories.
- **Emergency Recovery Terminal:** `tools/recovery-rescue.sh` provides zero-dependency
  `--safe-mode`, `--restore-backup`, and `--restore-efi` modes.
- **Never** auto-reboot, reset NVRAM, alter SIP/AMFI, or overwrite live `NVMTLDriver.bundle`
  in place.

---

## 8. Known Limitations, Deferred Items & Honest Boundaries

1. **G2 4x MSAA fail-closed to RADV (`mask=0x800`).** GFX11 has no FMASK/CMASK; MSAA color is a
   tiled addrlib surface (`SW_64KB_R_X`/`S_X`/`D_X` + `SQ_RSRC_IMG_2D_MSAA` T#). G2 models only
   1x `SW_LINEAR` 2D surfaces and rejects every MSAA pass before shader compile / ISA
   registration / Set-0 work (`NVMTL_G2_REJECT_MSAA_UNSUPPORTED`), falling back to RADV which
   passes `4096/4096` with 0 faults. Native 4x MSAA requires GFX11 tiled addrlib geometry
   research (Wave 15 track). Wave 14C also removed the embedded resolve AIR/resolve continuation
   code and the 4-plane T# builder; the generic barrier/continuation emitter primitives remain
   unit-tested for future tiled-MSAA work.
2. **Same-CB multi-pass RTT remains opt-in (`NVMTL_RENDER_MULTIPASS=1`).** Same-command-buffer
   G2→G2 `multipass_rtt_same_cb` is covered natively with feedback-loop rejection and the
   inter-pass barrier, but 2-encoder command buffers and multipass shadow-diff still require the
   opt-in multipass bridge; default single-pass capture refuses fail-closed to RADV.
3. **idle GFXOFF remains default-OFF.** `PHX_GFXOFF=0` / `PHX_SDMA_UNHALT=0` are unchanged;
   Wave 9B's bounded soaks reported `entries_delta=0` under active desktop load and kernel
   `debug.phx_pm_edc_gfx_max_consec=4 > 2`. A true quiet-desktop idle A/B and a policy review
   of the kernel consecutive counter remain open; no idle-power savings are claimed.
4. **Native opt-in is default-OFF and never auto-enabled for critical processes.** All Wave
   10–14E Native Metal paths require explicit opt-in (`NVMTL_BACKEND=native`, `NVMTL_RENDER_G2=1`,
   `NVMTL_RENDER_G2_AIR_NIR=1`, `NVMTL_RENDER_PRESENT=1`, `NVMTL_NATIVE_BUS_TAKEOVER=1`, or
   `native_optin=1` in `app-profiles.conf` / `NVMTL_NATIVE_APP_ALLOWLIST`). `WindowServer`,
   `loginwindow`, `CoreDisplay`, `Dock`, `WindowManager`, `SystemUIServer` are hard-guarded.
5. **PMF is not a hard ≥ 35 W guarantee.** `PhxCPPC 1.0.4` accepts `ALIB(0x0C)=45000` at the ACPI
   layer with 0 errors / 0 disarmed, but the ThinkBook EC/PMFW oscillates `StapmCurrentLimit`
   under load; the 3-strike backoff (`cppc_max=130`) and recovery (`≥ 40 W → 160`) stay
   fail-closed, and the watch ignores idle low-STAPM events (`load_min=25000mW`).
6. **Wave 13B P12-3/GFXOFF, observer VRAM settling, P12-1 env A/B.** The standalone
   `NVMTL_WS_HOTPATH_OPT=0` vs `=1` `sample WindowServer` A/B and the
   `render_tessellation_safety_gate` `post_settle_sec` pre-warm remain open follow-ups
   (unchanged from `v0.11.0`).
7. **VCN / VideoToolbox boundaries.** `vp09` remains excluded from the default 5-codec bundle
   (macOS x86_64 VT broker returns `-12906` before consulting registered factories); VCN 4.0.2
   B-frame encode remains audited/deferred (IPPP default); FairPlay DRM is unavailable on
   Hackintosh SMBIOS configurations.
8. **Deferred / out of scope:** external display bring-up (HDMI / USB-C DP), S3/S0ix/S4 sleep
   and wake, hardware generalization beyond `gfx1103`, and the remaining 2/113 Stage 3 graphics
   shaders that stay fail-closed `UNSUPPORTED:VISFN:table` with no dylib ABI change.
9. **`PhxCPPC.kext` (1.0.4) is not inside the staged GPU tarball** (owner-managed OpenCore
   `EFI/OC/Kexts` kext, matching the `v0.10.0`/`v0.11.0` layout); its identity is recorded in
   §5.2 and its staged installer bundle is
   `/Users/Shared/nullarc-wave14b-stage-20261222/`.
10. **`phx-vcn.sh` live copy:** the repo `tools/launchd/phx-vcn.sh` carries the PR #172 quote
    fix and is shipped in the release archive; the live
    `/Library/Application Support/Nullarc/phx-vcn.sh` copy is only updated by an owner-approved
    sync.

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
- **VCN GPUVM opt-in:** `debug.phx_vcn_gpuvm=1` remains guarded by build 36 + 7 fault
  counters + `debug.phx_vcn_gpuvm_faults` + kill switch.
- **GFXOFF default-OFF:** `PHX_GFXOFF=0` / `PHX_SDMA_UNHALT=0` remain default-OFF; never
  loosen the fail-closed soak gate without owner-approved PMFW evidence.
- **Do not merge/tag/publish:** merge, tag creation, and GitHub Release publication require
  fresh explicit owner approval.

---

## 10. Verification Summary (Offline)

| Gate | Command | Expected |
|---|---|---|
| Release bundle unit suite | `nice -n 15 python3 -B tests/test_build_release_bundle.py` | PASS (incl. v0.12.0 profile, 26-key SMC gate) |
| v0.8.0 pipeline/release suite | `nice -n 15 python3 -B tests/test_release_v080_pipeline.py` | PASS |
| Phase 15 loader/roadmap suite | `nice -n 15 python3 -B tests/test_stage3_phase15_loader_unblock.py` | PASS (roadmap tokens preserved) |
| v0.12.0 synthetic bundle | `nice -n 15 python3 -B tools/build_release_bundle.py --version v0.12.0 --synthetic-fixture --dry-run --json` | exit 0, `kext_build=36`, `trust_cdhash_count=9`, `smc_total_key_count=26` |
| Privacy audit (full repo) | `nice -n 15 python3 -B .github/scripts/privacy_audit.py` | 0 violations |
| Privacy audit (diff) | `nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main` | 0 violations |
| Offline CI | `nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 1` | 0 FAIL / 0 TIMEOUT / 0 SKIPPED |
| Release archive pre-flight | `nice -n 15 python3 -B tools/build_release_bundle.py --version v0.12.0 --stage-dir .../stage --out-dir .../dist --json` | round-trip PASS, 9-CDHash parity, 0 privacy findings |
