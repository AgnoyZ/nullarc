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

## Active Roadmap (`v0.5.0` Track)

### P0 — Deployment Safety & Telemetry Correctness
- **Unified Installer `v0.4.0` Upgrade**: Preserve & auto-regenerate `NMTrustList.kext` in AuxKC on driver updates, track all v2/VCN/zerocopy/PM LaunchDaemons and scripts in-repo, and add macOS OTA `PhxGPU` self-heal recovery (inspired by upstream PR #43).
- **v2 VRAM Telemetry Fix**: Wire `BoTable`/`UmaPool` alloc/free deltas into `PhxTelemetryTracker` so `debug.phx_vram_used_bytes` and per-process VRAM telemetry report real values.

### P1 — Idle Power Efficiency & 120 Hz Frame Latency
- **Opt-In Idle GFXOFF (`PhxBringup` v2)**: Implement fail-closed, refcount-interlocked `debug.phx_gfxoff` (default `0`, verifying SDMA0 unhalt before enabling and disallowing across submits/VCN/resets; cf. upstream PR #25) while keeping `kKextBuild=36`.
- **Per-App Runtime Sync Profiles & 120 Hz Profiling**: Extend `nvmtl_app_profile.h` with cache-invariant runtime sync overrides so heavy surface-commit waits (`NVMTL_SURFACE_COMMIT_WAIT`, etc.) can be scoped to camera/conferencing apps, and unify `NVMTL_VCNVT` / `NVMTL_VCN_VT`.

### P2 — VCN 4.0.2 Codec Expansion & Metal/AI Closure
- **VCN 4.0.2 AV1 / VP9 Decode, Zero-Redundant-Copy & Encoder Enhancements**: Remove the intermediate `std::vector` decode copy (direct-to-`CVPixelBuffer` plane readback), add VCN 4.0.2 VP9 & AV1 (8/10-bit) hardware decode pipelines, and add HEVC Main10 10-bit hardware encode + B-frame assessment/support.
- **Metal Ray Tracing End-to-End & Wave32 AI Matrix**: Validate Metal API `MTLAccelerationStructure` + `ray_query` readback on live 780M, track `libnvmtl_translate` `[[amplification_id]]` lowering for Vertex Amplification `count=2`, and expand audited Wave32 local AI coverage.

### P3 — Ongoing Security & Architecture Hygiene
- Trim `NMTrustList.kext` to the minimal live 7-CDHash set and keep repo/docs/worktrees aligned with releases.
- Long-term: eliminate the remaining `phxdebug=1` requirement by moving MES boot initialization in-kernel or behind a one-shot boot-latch selector.

---

## Deferred (Pending Hardware / Scope Priority)

- External display support (HDMI / USB-C DP hotplug and multi-pipe DCN 3.1.4).
- Full system S4 hibernation/wake validation with zero-copy enabled.
