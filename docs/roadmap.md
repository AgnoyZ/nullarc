# NullArc Roadmap (`AgnoyZ/nullarc`)

**Engineering principle**: Staged, evidence-driven bring-up and optimization. Every kernel, display, video, and security milestone ships with offline regression tests (ASan/UBSan or Python harness), a reversible backup/rollback script, and live Radeon 780M (`gfx1103`, macOS Tahoe 26.7.2) acceptance with zero GPU/display faults.

---

## Completed Milestones (Shipped in `v0.4.0`, PR #1–#22)

### Phase 1 — RDNA 3 Core Bring-Up, Memory Coherence & Power Management
- PSP v13 firmware staging, SMU/IMU bring-up, MES v11 queue scheduling, and per-process GPUVM in `PhxBringup.kext` v2 (`kKextBuild=36`).
- Full 4 GiB UMA VRAM heap (`phx_uma_vram=2`) with `clflush+mfence` coherence fix and global `WiredBudget` (`6144 MiB` cap).
- Dual-layer Wave32 + auto-injected `RADV_PERFTEST=cswave32` safety interlock, scoped `NVMTL_ALLOW_NN`, and `nmplugin` set-0 descriptor array fix.
- Persistent SMU GPU power management (`cg=1`, `mode=1`) and Zen 4 `PhxCPPC.kext` (`EPP=128`), plus cold-boot desktop load optimization (~15–16 s faster zero-copy/VCN readiness).

### Phase 2 — DCN 3.1.4 Zero-Copy Display Pipeline
- Layer-3 asynchronous zero-copy flip thread (`debug.phxfb_zerocopy=1`, `debug.phxfb_zc_async=1`, PR #9) and scaled HiDPI `NVMTL_PHX_SURFSHARE` zero-copy (PR #10).
- Dedicated BAR0 128 KiB physical VRAM double-buffered DCN 3.1.4 hardware cursor with CNVC/HUBP gamut-bit clearing and TTU programming (`debug.phxfb_hwcursor=1`, PR #12 & #16).
- Opt-in 10-bit SDR (`ARGB2101010`, `debug.phxfb_10bit`, PR #13) with dynamic 11↔22 mode-table refresh and `EBUSY` sysctl gate.
- Independent eDP backlight state machine (`phx::backlight::PowerState` + `fBlLock`, PR #19) preserving exact user brightness across display sleep/wake and mode rebinds.

### Phase 3 — Metal Compatibility, Shader Caches & Local AI
- Persistent verified `NVC1` / `ag1` / `vkpipe1` shader caches (PR #1), Metal device-loss recovery (PR #2), per-app compile profiles (PR #3), packed YUV 4:2:2 (PR #4), event-wait benchmark harness (PR #5), RADV-probed Metal capabilities (PR #6), and AIR imageblock fixes (PR #7).
- Wave32-interlocked local AI inference wrapper on RADV Vulkan (`tools/ai/nullarc-ai.sh`, PR #14) and live 780M Vulkan hardware ray-tracing verification (`tools/rtprobe/`, PR #15).

### Phase 4 — VCN 4.0.2 VideoToolbox Hardware Decode & Encode
- v2 `PhxBringup` coherent all-MC VCN 4.0.2 transport with Linux-aligned `vcn_v4_0_stop_dpg_mode` power-down contract (PR #17).
- `libphxvcnvt.dylib` VideoToolbox plugin for H.264 / HEVC Main / HEVC Main10 (P010) decode and H.264 / HEVC encode (PR #18).
- Signed `NVMTLDriver.bundle` repack with embedded `libnmxvt.dylib` / `libnvencvt.dylib` and `NVMTL_VCNVT=1` automatic zero-`dlopen` GUI injection (PR #20).

### Phase 5 — Kernel/Userspace Security Hardening & Strict AMFI
- v2 CSPRNG 64-bit `SurfaceShare` cookie with constant-time compare, overflow-safe `BoTable`/`WiredBudget` arithmetic, WindowServer selector-22 guard, and `nvmtl_safe_fopen` (`O_NOFOLLOW | O_CLOEXEC`, regular single-link owner checks) (PR #21).
- `NMTrust.kext` 1.0.0 (Lilu plugin) + AuxKC `NMTrustList.kext` per-CDHash + root-directory allow-list, removing `AMFIPass.kext` and `amfi=0x80` / `amfi_get_out_of_my_way=0x1` system-wide.

---

## Completed After `v0.4.0` (PR #23–#33)

- **Documentation baseline (PR #23)**: README, INSTALL, KNOWN_ISSUES, BUGS and roadmap aligned with the v0.4.0 architecture and strict-AMFI baseline.
- **Unified installer v0.4.0 (PR #24)**: strict-AMFI `NMTrustList.kext` preservation and regeneration on AuxKC rebuilds, version-controlled launchd plists/scripts, existing AuxKC kext preservation, and OTA `PhxGPU` snapshot/restore recovery (`restore-phxgpu`).
- **Per-app runtime sync profiles & unified VCN gate (PR #25)**: runtime-only sync overrides (`surface_commit_wait`, `schedule_after_surface_writes`, `ws_wait_internal`, budget) that preserve existing cache-invariant profile keys, plus a single `NVMTL_VCNVT` / `NVMTL_VCN_VT` gate shared by GUI registration and the VCN UserClient transport ([docs/ITEM68-SYNC-AUDIT-AND-120HZ-BASELINE.md](ITEM68-SYNC-AUDIT-AND-120HZ-BASELINE.md), [docs/NVMTL-APP-PROFILES.md](NVMTL-APP-PROFILES.md)).
- **Metal ray tracing end-to-end (PR #26 + #29)**: mutable acceleration-structure descriptors (`VK_DESCRIPTOR_TYPE_MUTABLE_EXT`, `nvmtl_rt_desc.h`, fail-closed `supportsRaytracing`, AS pool band); live verified **512/512 hits @ 0.318 ms, 0 errors**. Vertex Amplification `count=2` and Geekbench 6 `MPSGraph` `depthwiseConv_3x3` (B-29) classified `BLOCKED_BY_UPSTREAM_TRANSLATOR` in closed-source `libnvmtl_translate.dylib`, not open plugin bugs ([docs/ITEM70-RT-VA-AI-MATRIX.md](ITEM70-RT-VA-AI-MATRIX.md)).
- **v2 VRAM telemetry & opt-in idle GFXOFF (PR #27)**: `debug.phx_vram_used_bytes` now receives live visible-VRAM/high-UMA/GTT/host BO deltas with exact retirement/teardown decrements (fixed and live verified); opt-in `debug.phx_gfxoff` (default off) with fail-closed SDMA0-halt guard and refcounted submit/VCN/reset interlock live verified; true idle GFXOFF still pending SDMA0 unhalt (`MESBOOT_SDMA=1` / `sdma6.cpp` follow-up).
- **VCN 4.0.2 decode/encode expansion (PR #28)**: zero-redundant-copy VT output, VP9/AV1 hardware decode pipelines with VideoToolbox registration, and HEVC Main10 10-bit P010 hardware encode. Remaining boundaries: VP9 on macOS x86_64 has a VT broker `-12906` quirk; B-frame encode audited and deferred (IPPP remains default) ([docs/VCN-402-AV1-VP9-ENC-ENHANCEMENTS.md](VCN-402-AV1-VP9-ENC-ENHANCEMENTS.md)).
- **Baseline/CI alignment (PR #30)**: `AGENTS.md` realigned with `main`, repository drift tests repaired, full `make test` green, and a macOS Intel offline CI job active. This is offline/CI evidence, not a hardware acceptance run.
- **GFXOFF telemetry and interlock (PR #31)**: `GRBM_STATUS` mask corrected (`0x0DE3 -> 0x2004`), `smu13 cgPolicy` made parked-aware, and SDMA0 CGCG / RLC arm readback added. Live 780M verification recorded **17/17 real-silicon GFXOFF entries/wakes** (20 s A/B + 60 s soak, 0 faults, average socket 16.45 W → 14.73 W, 1.87 W dip) under controlled SDMA0 unhalt; default boot remains `debug.phx_gfxoff=0` / SDMA0 halted.
- **UMA/BO/GPUVM/reset hardening (PR #32)**: 14 real UMA/BO/GPUVM/SurfaceShare/SoftReset/Watchdog/ClientTeardown/NVMTL `DeviceRemoved` fixes plus 3 ASan+UBSan stress suites (`test-core` 34/34). Live 5-process concurrent Metal+IOSurface + abrupt `_exit(0)` stress verified a 0-byte VRAM leak (`+138.4 MiB -> delta 0`) and 0 faults.
- **128 MiB VCN coherent arena (PR #33)**: high-UMA `uma-wb-chunk` arena (`134,217,728 B`, `debug.phx_vcn_arena_source=1` default with a `/Users/Shared/gpu/phxvcn-arena-bar0` kill-switch). Live `vcn_media_probe --live --expect-pool-mib 128` passed 0 failures across H.264/HEVC/Main10 dual-path encode+decode and an AV1 8/10-bit 1080p hardware VT preflight; 12-bit SIP audit documented (`0x87F` live, `0x803`/`0x843` minimal runtime candidates).
- **App-profile comment parsing + opt-in clock floor (Item #80)**: `nvmtl_profile_parse()` skips `#` comments before tokenizing, so long/indented comments no longer reject the whole file (offline covered, including the exact documented preset); `debug.phx_pm_gfx_min` adds an opt-in PM floor (default `0` = PMFW MinGfxClk) that clamps inside the DPM range and at or below SoftMax. Live `app-profiles.conf` A/B had already verified ~55× `-commit` latency reduction for ordinary apps while preserving camera/video-call/VT/UURemote `strict_sync` and WindowServer `compositor`.

---

## Active Roadmap (`v0.5.0` Track)

### P0 — Power, Video & Security Follow-ups
- **True idle GFXOFF**: turn the controlled, opt-in SDMA0-unhalt path that PR #31 live-verified (17/17 entries/wakes) into a supported, default-on policy while retaining the halted fail-closed default (`debug.phx_gfxoff=0`) and `kKextBuild=36`.
- **VCN 4.0.2 remaining boundaries**: the 128 MiB coherent arena for AV1 1080p is live verified (PR #33, `vcn_media_probe --live --expect-pool-mib 128`); resolve or document the VP9 macOS x86_64 VT broker `-12906` quirk and keep zero-redundant-copy VT decode. B-frame encode stays deferred until Mesa/VCN 4.0.2 deltas and VT reorder timing can be verified on hardware.
- **Security & architecture hygiene**: trim `NMTrustList.kext` to the minimal live CDHash set; keep `phxdebug=1` until `mesboot` selectors `102`/`108–112` move in-kernel or behind a one-shot boot-latch selector; keep every `boot-args` edit synchronized with sealed `boot_args_sha256`; evaluate the documented 12-bit SIP candidates (`0x803`/`0x843`) without changing live security state outside an approved maintenance window.
- **120 Hz latency and power profiling**: validate per-app runtime sync presets with camera/video-call and IOSurface-sharing workloads (the long-comment parser fix keeps the documented preset loadable), and evaluate the opt-in `debug.phx_pm_gfx_min` clock floor for heavy-desktop smoothness while keeping global safe defaults.

### P1 — Translator-Blocked Boundaries
- Vertex Amplification `count=2` (B-36) and Geekbench 6 `MPSGraph` `depthwiseConv_3x3` (B-29) remain translator-bound. Item 76 added a reproducible `tools/translator` build, offline-verified `ViewIndex` emission through `nvmtl_translate_set_vertex_amplification_count`, and a read-only mixed-storage pointer-phi lowering; the plugin render path and the store-through merge lowering are still open ([docs/TRANSLATOR-PIPELINE-B29-B36.md](TRANSLATOR-PIPELINE-B29-B36.md)). Do not weaken fail-closed behavior while those land.

### P2 — Ongoing Coverage
- Expand audited Wave32 local AI coverage and keep offline regression/CI coverage aligned with the live-verified baseline, including the macOS Intel offline CI job added in PR #30.

---

## Deferred (Pending Hardware / Scope Priority)

- External display support (HDMI / USB-C DP hotplug and multi-pipe DCN 3.1.4).
- Full system S4 hibernation/wake validation with zero-copy enabled.
- VCN 4.0.2 B-frame encode (audited; IPPP-only remains default).
