# Known Issues & Current Boundaries (`main`, current `v0.9.0` baseline `e0dd0ce7`)

Verified baseline platform: **ThinkBook 16 G6 AHP** (AMD Ryzen 7 8845H, Radeon 780M / RDNA 3 `gfx1103`, 2560×1600 120 Hz eDP, macOS Tahoe 26.7.2 `25G332`, strict AMFI enabled via `NMTrust.kext` + `NMTrustList.kext`).
Repository: `AgnoyZ/nullarc` (forked from `luuumi-dev/nullarc`).

---

## 1. Active Technical Gaps & Tracked Optimizations

### [KI-03] Idle GFXOFF is opt-in and live verified under controlled SDMA0 unhalt
- **Status**: Implemented (P1); still opt-in, default boot stays gate-off / SDMA0 halted.
- **Detail**: PR #27 added opt-in `debug.phx_gfxoff` (default `0`, gate-off is a zero-traffic no-op), the fail-closed SDMA0-halt guard (`EBUSY` refusal instead of arming), and the refcounted submit/VCN/reset interlock. PR #31 corrected the `GRBM_STATUS` mask (`0x0DE3 -> 0x2004`), made `smu13 cgPolicy` parked-aware, added SDMA0 CGCG and RLC arm readback, and verified **17/17 real-silicon GFXOFF entries/wakes** (20 s A/B + 60 s soak, 0 faults, average socket power 16.45 W → 14.73 W, dip 1.87 W) with SDMA0 deliberately unhalted. This was a controlled, opt-in live run: the default boot path still leaves `debug.phx_gfxoff=0` and SDMA0 halted, so making unhalt/default-on a supported configuration remains follow-up work. Keep `kKextBuild=36`.

### [KI-04] VCN 4.0.2 codec, arena and VT boundaries
- **Status**: Partially implemented (P2).
- **Detail**: PR #28 landed zero-redundant-copy VT decode (direct-to-`CVPixelBuffer` output sink), VCN 4.0.2 VP9/AV1 decode pipelines with VideoToolbox registration, and HEVC Main10 10-bit P010 hardware encode. PR #33 landed the 128 MiB high-UMA coherent arena (`uma-wb-chunk`, `134,217,728 B`, `debug.phx_vcn_arena_source=1`), and Item #79 live-verified real AV1 8-bit and 10-bit 1080p hardware decode on 780M with exact source luma match and 0 faults (`vcn_media_probe --live --expect-pool-mib 128`). Remaining boundaries:
  - VP9 on macOS x86_64 hits a VT broker `-12906` quirk. Item #79 root-caused it: the plugin's
    `vp09` factory registers and appears in `VTCopyVideoDecoderList`, but VT's decoder selection
    only consults registered factories for codecs in the Intel platform codec set, so no factory
    is ever called. This is an OS framework boundary, not a plugin bug; the parser/decoder/VT
    registration and opt-out gates stay in place ([report](docs/VCN-AV1-VP9-AND-BENCH-REPORT.md)).
  - B-frame encode is audited and deferred; the encoder remains IPPP-only until the Mesa/VCN 4.0.2 deltas and VT reorder queue semantics can be verified on hardware ([docs/VCN-402-AV1-VP9-ENC-ENHANCEMENTS.md](docs/VCN-402-AV1-VP9-ENC-ENHANCEMENTS.md)).

### [KI-06] Upstream translator-blocked Metal paths (Vertex Amplification & MPSGraph)
- **Status**: `BLOCKED_BY_UPSTREAM_TRANSLATOR` (P2), narrowed by Item 76.
- **Detail**:
  - RADV exposes `VK_KHR_multiview` (`maxMultiviewViewCount=8`) and `nvmtl_vertex_amplification.h` is ready. Item 76's `tools/translator/patches/0003` exposes the translator's existing `[[amplification_id]]` → `BuiltIn ViewIndex` lowering through a new C ABI setter and is offline-verified (`OpCapability MultiView`, valid SPIR-V). The plugin still reports `supportsVertexAmplificationCount:2 = NO` until its render pass supplies the multiview `viewMask` ([docs/ITEM33-METAL-CAPABILITIES.md](docs/ITEM33-METAL-CAPABILITIES.md), [docs/TRANSLATOR-PIPELINE-B29-B36.md](docs/TRANSLATOR-PIPELINE-B29-B36.md)).
  - Geekbench 6 Metal (`MPSGraph` `depthwiseConv_3x3`, B-29) fails inside the same translator (`pointer merge storage mismatch Function vs Private`). Item 76's patch `0002` lowers the read-only form of that merge to valid SPIR-V; the cached module stores through the merge, which Vulkan cannot represent, so the app path stays blocked. Both remain translator limitations, not open `src/nmplugin` bugs.
  - Metal ray tracing end-to-end is **no longer open**: PR #26 + #29 added mutable acceleration-structure descriptors (`VK_DESCRIPTOR_TYPE_MUTABLE_EXT`, `nvmtl_rt_desc.h`) and live verification passed 512/512 hits @ 0.318 ms with 0 errors ([docs/ITEM70-RT-VA-AI-MATRIX.md](docs/ITEM70-RT-VA-AI-MATRIX.md)).

### [KI-07] RDNA 3 Wave32 constraint for Apple Neural Network / MPS kernels
- **Status**: Mitigated by hard interlock.
- **Detail**: Apple `MPSNeuralNetwork` / `Espresso` shaders assume 32-lane simdgroup barriers and hard-lock RDNA 3 (`gfx1103`) under Wave64. `NVMTL_COMPUTE_WAVE_SIZE=32` (which auto-injects `RADV_PERFTEST=cswave32`) and scoped `NVMTL_ALLOW_NN` prevent Wave64 hangs. Some closed-source `metal2vulkan` AIR translation edge cases remain upstream translator limitations classified `BLOCKED_BY_UPSTREAM_TRANSLATOR` (see KI-06).

### [KI-08] System Integrity Protection (SIP) remains disabled
- **Status**: Platform constraint.
- **Detail**: While AMFI / Library Validation is now strictly enforced via `NMTrust.kext`, AuxKC management and `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU` still require `csr-active-config = 7F080000`. PR #33 audited the 12-bit SIP mask: live hosts report `0x87F`, while `0x803` / `0x843` are documented as minimal runtime candidates. The audit changed no live SIP/NVRAM value.

### [KI-10] P12-3 live SDMA6/GFXOFF soak deferred — SMU13 `EDC_GFX` blocks soak preflight
- **Status**: **PENDING** (Wave 8B owner-approved PMFW/SDMA6 verification); W8-K2 offline diagnosis landed in [`docs/WAVE8-K2-SMU13-EDC-GFX-DIAGNOSIS.md`](docs/WAVE8-K2-SMU13-EDC-GFX-DIAGNOSIS.md). Offline unit tests and `CPPC_EPP=160` harness compatibility PASS, live soak acceptance is **not claimed**.
- **Detail**: `tools/power/phx_gfxoff_soak.sh --live` fails closed on the default booted baseline (SDMA0 halted, by design). After the kernel's documented opt-in `debug.phx_gfxoff_sdma_unhalt=1`, SDMA0 unhalt succeeds on the 780M (`sdma_ok=1`, `F32=0x08084000`, `CNTL=0x10002440`, `CGCG=0x00400002`) and `CPPC_EPP=160` is accepted, but `debug.phx_pm_throttler=4096` (SMU13 `ThrottlerStatus` bit 12 = `THROTTLER_STATUS_BIT_EDC_GFX`, oscillating with `0`/`1`/`4096`/`4097` vs memory clock) makes the harness refuse before arming GFXOFF. Result: `debug.phx_gfxoff=0`, entries=0, wakes=0, errors=0, 0 fault counters, no soak summary. W8-K2 confirmed the DriverIf 8 bit map (bit 12 `EDC_GFX`, in the 13-bit SMU 13.0.4 list without SMU11's `THM_CCLK`), verified the exact `SmuMetrics_t` 160-byte layout (+84/86/88/90/92/120/140/156), found no kernel bit-decode or minimal SDMA0 unhalt bug, and kept the fail-closed gate unchanged. Do not loosen the gate without Wave 8B PMFW proof. Residual after the diagnostic: SDMA0 remains unhalted until the next reboot (`phx-power-tune.conf` stays `PHX_SDMA_UNHALT=0`, `PHX_GFXOFF=0`).

### [KI-11] `PhxBringup 50B241DD` v2 sysctl OID cap (128) drops 7 PM power-limit/STAPM OIDs
- **Status**: **FIXED OFFLINE on `main`** (Wave 8A W8-K1); awaiting the next kext build/install (new UUID; `kKextBuild=36` unchanged). The live `50B241DD` binary still exhibits the 128-slot cap until that kext revision is deployed.
- **Detail**: `src/phxbringup/core/backend_iokit.cpp` now uses `static constexpr uint32_t kMaxSysctlOids = 256` (`oids[kMaxSysctlOids]`, `static_assert(kMaxSysctlOids == 256)`, loud overflow log and 75% high-water diagnostic); `src/phxbringup/core/backend_sim.cpp` mirrors `kSysctlCap = 256`. Registered demand is 129 rows (66 base + 1 gate + 19 power-notify + 15 VCN + 4 VCN-GPUVM + 16 GFXOFF + 1 PM floor + 7 final PM power-limit rows), leaving **127 slots** of headroom. The new offline regression `tests/core/test_sysctl_oid_capacity.cpp` proves all 8 tables register (129/256, zero dropped tables), the 7 PM rows `debug.phx_pm_power_limit_mw`, `_hold`, `_applied`, `_errors`, `_rejected`, `debug.phx_pm_stapm_opn_mw`, `debug.phx_pm_stapm_cur_mw` are accepted, overflow is refused whole-table, and `kKextBuild == 36`; it is wired into `make test`, `make test-core`, `make test-sysctl-oid-capacity`, and `tools/nullarc_offline_ci.py`. On live `50B241DD`, `debug.phx_pm_target=50` and `debug.phx_cppc_epp=160` remain intact, 0 runtime faults, and `phx_gfxoff_soak.sh` skips the optional STAPM check gracefully until the OIDs return.

### [KI-12] Wave 7 live opt-in caveats (native bus, present closure, P12-1 visual A/B)
- **Status**: Offline fixes landed for W8-N1/W8-N2 (Wave 8A / Item 218); live re-verification is **PENDING**.
- **Detail**:
  - **W8-N1 offline fix (root cause of `transport_source=0 bus_created=0 failures=1`)**: `NVMTLDevice` wired the unified bus with `allow_system_iokit=0`, so `nvmtl_phx_transport_create_borrowed()` rejected an otherwise valid borrowed N48N connection and fell back to RADV. The bridge now passes `allow_system_iokit=1` under the `NVMTL_BACKEND=native` gate, borrows RADV's adopted connection when present, and otherwise opens a cleanly owned transport (contexts + connection destroyed on device teardown; open/ABI failure fails closed to RADV with zero leaks). Offline ASan/UBSan `test_native_bus_phx_bridge` covers unset/radv default-off, borrowed, owned-acquisition and open-failure cases.
  - **W8-N2 offline fixes**: G2 render color attachments now resolve linear host-backed IOSurface targets through the selector-23 VMID-B import cache (pinning/releasing leases across async flight and shadow-diff VA override), and `metal_native_render_g2_probe` adds `iosurface_vbo_triangle` / `iosurface_textured_load` scenes with non-zero color0 original VA so `NVMTL_RENDER_SHADOW_DIFF=1` deterministically exercises `shadow-diff[g2]`. A new offline-first `tools/metal_native_present_probe.m` exercises headless `CAMetalLayer` `nextDrawable` + `presentDrawable:`; the plugin now logs `native present:` telemetry and the `non_linear` present counter is reachable.
  - **Wave 7 live observations (historical; addressed offline above, live re-check pending)**: `NVMTL_BACKEND=native` live `metal_air_tex_probe` logged `native bus: NVMTL_BACKEND=native (transport_source=0 bus_created=0 failures=1)` and fell back cleanly to RADV with 2/2 kernels `4096/4096 exact`, exit 0, 0 faults. `NVMTL_RENDER_PRESENT=1` was accepted with 9/9 exact G2 checks and 0 faults, but the staged offscreen probes allocate no `CAMetalLayer`/drawable; drawable-backed native present closure and counters were not triggered. G2 offscreen scenes produced no `shadow-diff[g2]` log (needs non-zero color0 original VA); the live shadow-diff engine was exercised via the G1 compositor probe (`status=exact`, 4096/4096 exact, `max_delta=0`).
  - P12-1 live status is partial: `render_windowserver_120hz_soak` PASS (5.0 s), WindowServer PID 204 stable, 0 faults, 0 `hang_diag`; the standalone `sample` A/B and Liquid Glass visual check remain PENDING for owner-approved Wave 8 live capture, with the read-only `tools/bench/p12_ws_hotpath_ab.py` parser now available (W8-E1).
  - `browser_safari_webgl_vt_observer`'s old fixed 5 s `min_zc_flips_delta=60` threshold was marginal on this panel cadence (52 observed once at `gpuvm=1`; two targeted reruns PASSED 2/2, 0 faults). **Addressed offline in W8-E1**: replaced by a window-normalized `min_zc_flip_rate_hz=5.0` floor plus a 3-segment final-segment freeze guard (`0`-flip regressions and freezes still fail); live re-verification remains a Wave 8 acceptance item.
  - `phx-vcn.sh` passed the quoted ioreg backing value (`backing="uma-wb-chunk"`) into its case matcher, producing a cosmetic `WARN: high-UMA arena unavailable; kernel fell back to "uma-wb-chunk" pool=134217728` even though `pool=134217728` is the expected 128 MiB value. **Addressed offline in W8-E1**: `ioreg_prop` now strips one surrounding quote pair, so `uma-wb-chunk` + `pool=134217728` emits no spurious WARN while genuine `bar0` / short-pool fallbacks still WARN; the live `/Library/Application Support/Nullarc/phx-vcn.sh` copy stays untouched until the owner-approved W8-E2 EFI/AuxKC sync.

### [KI-13] `debug.phx_wait_timeouts` counts Mesa's 20 ms slice expiry (not a GPU hang)
- **Status**: Documented + observability added offline (Wave 8B RC3, Item 221); `kKextBuild=36` unchanged.
- **Detail**: `debug.phx_wait_timeouts` increments on Mesa's `_wait_generic` 20 ms `WAITSEQ` polling slices: any blocking `vkWaitForFences` is chopped into ≤20 ms kernel `WAITSEQ` calls, and one that returns before the target retires adds one `noteWaitTimeout` observation. It is a **slow-fence (>20 ms) canary**, not a fault (`debug.phx_hang_kills=0`, `debug.phx_soft_resets=0` in a healthy run; with the watchdog armed no first-fault snapshot is captured). Wave 8B adds read-only `debug.phx_wait_timeout_last_{pid,queue,seq,fence,count}` rows in `PhxV2Tables.h`, fed from `Scheduler::waitTimeoutSnapshot`, so the last matched ticket can be attributed without a `sample` or a fault; the `phx_wait_timeout_last_*` sequence/fence rows are int64. Also fixed: `nvmtl_pm4_phxn_transport.h` no longer rewrites `timeout == 0` to `PHXN_WAIT_CAP_NS` (2 s), so a zero-timeout `WAITSEQ` stays a non-blocking query exactly like `nvmtl_phxn_c_wait_seq`.

---

## 2. Resolved After `v0.4.0` (PR #24+, through `v0.8.0`)

| Item | Resolution |
|---|---|
| **KI-05** `phxdebug=1` boot-arg removal & in-kernel boot | **Resolved and live-verified since Wave 3 / `v0.7.0`, re-verified in `v0.8.0`:** `PhxBringup` v2 boots zero-`phxdebug=1` via in-kernel selectors 128 `PHXN_SEL_BOOT_BRINGUP` (MES/KIQ/GART/queue bring-up + claim) and 129 `PHXN_SEL_BOOT_FW_STAGE` (bounded PSP firmware staging replacing `bringup5.sh`), with host baseline `phx-build=36`, `phx-boot-state=2`, `phx-startup=31`, `phx-debug=No`. `phxdebug=1` remains required only for legacy `mesboot` hosts and must stay synchronized with sealed `boot_args_sha256` startup configs. See [docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md](docs/INKERNEL-MESBOOT-NO-PHXDEBUG.md) and [docs/RELEASE-v0.8.0.md](docs/RELEASE-v0.8.0.md). |
| **KI-01** Installer `v0.4.0` strict-AMFI/daemon/OTA gap | PR #24: unified installer preserves and regenerates `NMTrustList.kext` in AuxKC, version-controls all v0.4.0 launchd plists/scripts, preserves existing AuxKC kexts, and adds sealed-snapshot OTA `PhxGPU` recovery (`restore-phxgpu`). |
| **KI-02** `debug.phx_vram_used_bytes` reported `0` | PR #27: `BoTable`/`UmaPool` byte deltas forward to `PhxTelemetryTracker` and per-PID telemetry; shared IOSurface BOs are accounted once; fixed and live verified. |
| **KI-09** macOS OTA updates could wipe `PhxGPU` | PR #24: OTA snapshot + atomic `restore-phxgpu` recovery validates signatures, repairs GPUBundles aliases and the `nvrm610.conf` hardlink, and cross-checks CDHashes. |
| **Metal RT end-to-end (B-45)** | PR #26 + #29: mutable AS descriptor band with fail-closed `supportsRaytracing`; live verified 512/512 hits @ 0.318 ms, 0 errors. |
| **Per-app sync stalls (B-43)** | PR #25: runtime-only per-app sync profiles and unified `NVMTL_VCNVT` gate; see [docs/ITEM68-SYNC-AUDIT-AND-120HZ-BASELINE.md](docs/ITEM68-SYNC-AUDIT-AND-120HZ-BASELINE.md). |
| **Baseline/CI drift (PR #30)** | `AGENTS.md` aligned with `main`, drift tests repaired, full `make test` green, and a macOS Intel offline CI job active. Offline/CI validated, not a hardware acceptance run. |
| **GFXOFF telemetry + interlock (PR #31)** | `GRBM_STATUS` corrected (`0x0DE3 -> 0x2004`), parked-aware `smu13 cgPolicy`, SDMA0 CGCG and RLC arm readback; live 780M verified 17/17 real-silicon GFXOFF entries/wakes (20 s A/B + 60 s soak, 0 faults, 16.45 W → 14.73 W average socket, 1.87 W dip) under controlled SDMA0 unhalt. Default boot remains `debug.phx_gfxoff=0` / SDMA0 halted. |
| **UMA/BO/GPUVM/reset hardening (PR #32)** | 14 real UMA/BO/GPUVM/SurfaceShare/SoftReset/Watchdog/ClientTeardown/NVMTL `DeviceRemoved` fixes plus 3 ASan+UBSan stress suites (`test-core` 34/34). Live 5-process concurrent Metal+IOSurface + abrupt `_exit(0)` stress verified a 0-byte VRAM leak (`+138.4 MiB -> delta 0`) and 0 faults. |
| **AV1 1080p coherent arena (PR #33)** | 128 MiB high-UMA VCN coherent arena (`uma-wb-chunk`, `134,217,728 B`; `phx-vcn.sh` default `debug.phx_vcn_arena_source=1`, `/Users/Shared/gpu/phxvcn-arena-bar0` kill-switch). Live `vcn_media_probe --live --expect-pool-mib 128` passed 0 failures (H.264/HEVC/Main10 dual-path encode+decode plus AV1 8/10-bit 1080p hardware VT preflight); 12-bit SIP audit documented (`0x87F` live, `0x803`/`0x843` minimal runtime candidates). |
| **App-profile file rejected by comments (Item #80)** | `nvmtl_profile_parse()` skipped `#` lines before the 8-token tokenizer, so a long comment (including the documented preset's own 14-word header) returned `-1` and silently disabled every profile. Fixed and covered offline; live `app-profiles.conf` A/B had verified ~55× `-commit` latency reduction for ordinary apps while preserving `strict_sync` for camera/video-call/VT/UURemote and `compositor` for WindowServer. |

---

## 3. Intentionally Deferred / Out of Scope on Current Hardware

- **External displays (HDMI / USB-C DP)**: DCN 3.1.4 / DMUB headers exist in `src/amd/`, but multi-head / hotplug bring-up is deferred until external monitor test hardware is available.
- **System Sleep / S4 Hibernation**: Phoenix laptops disable legacy S3 (`XS3`) in favor of S0ix; full S4 hibernate/wake validation with zero-copy is currently deferred.
- **VCN 4.0.2 B-frame encode**: audited and deferred (IPPP remains the default); see KI-04.
- **HDR10 on ThinkBook eDP**: The built-in CSOT `MNG007DA1-J` panel supports 10-bit SDR (`ARGB2101010`) @ 120 Hz natively, but has no HDR10 static metadata EDID block ([docs/ITEM47-10BIT-HDR10-BOUNDARY.md](docs/ITEM47-10BIT-HDR10-BOUNDARY.md)).

---

## 4. Major Historical Issues Resolved in `v0.4.0`

| Legacy ID | Issue | Resolution in `AgnoyZ/nullarc:main` |
|---|---|---|
| **B-10** | No hardware video decode/encode | Fixed in PR #17, #18, #20: VCN 4.0.2 coherent-MC kernel transport, Linux `vcn_v4_0_stop_dpg_mode` fix, `libphxvcnvt.dylib` H.264/HEVC decode & encode, zero-`dlopen` GUI auto-injection; extended in PR #28 with direct VT output, VP9/AV1 decode, and HEVC Main10 encode. |
| **B-32** | UMA memory sprawl / 4 GiB UMA zero-corruption | Fixed via 4 GiB UMA pool + `clflush+mfence` in `zeroUmaRange()`, v2 `WiredBudget` (`6144 MiB` global cap) & overflow-safe quotas (PR #21). |
| **B-15** | Apple NN / Preview PDF GPU hangs | Mitigated via dual-layer Wave32 + `RADV_PERFTEST=cswave32` hard interlock, scoped `NVMTL_ALLOW_NN`, and `nmplugin` set-0 descriptor array fix. |
| **HW Cursor** | Hardware cursor rendered as solid white square | Fixed in PR #12 & PR #16: dedicated BAR0 128 KiB physical VRAM double-buffer (`0x80_00FC_0000` / `0x80_00FD_0000`), CNVC/HUBP gamut-bit clearing, and HUBP cursor TTU programming. |
| **Brightness** | eDP brightness reset/clamped after display sleep or mode rebind | Fixed in PR #19: independent `phx::backlight::PowerState` + `fBlLock` separating user brightness from transient zero/dimming. |
| **AMFI** | System-wide AMFI disabled (`amfi=0x80`, `AMFIPass`) | Fixed in PR #21: `NMTrust.kext` + AuxKC `NMTrustList.kext` per-CDHash + root-directory allow-list; strict AMFI restored system-wide. |
| **B-07** | Intel AX210 Wi-Fi status / no AirDrop | Resolved on ThinkBook EFI (`AgnoyZ/thinkbook-16-g6-ahp-hackintosh` PR #3) via `ForbiddenItlwm 0.7.0` + `BTLEAdvFixup 0.9.13` + `-btleadv`. |
