# NullArc Phase 2 Driver Deep Integration (Item 137)

> **Validation Scope:** 100% offline code integration, ASan/UBSan + Python regression tests, and static/link/K1-K5 kext & bundle audits. ZERO live system mutations, ZERO EFI/AuxKC/NVRAM/SIP/AMFI changes, ZERO live GPU submissions, and ZERO reboots. Offline validation does **not** constitute hardware acceptance.

---

## 1. Summary of Deep Integration

Phase 2 wires the standalone pure-C11 resilience and hardware-generalization primitives introduced in Phase 1 (`phx_ctx_recovery`, `phx_hw_profiles`, `phx_vram_policy`, `phx_machine_quirks`) directly into `PhxBringup` (v2 kernel driver), `NVMTLDriver` (Metal userspace plugin), and `PhxAccel` (`PhxAMDFB` framebuffer), while keeping `kKextBuild = 36` and preserving bit-for-bit ThinkBook 16 G6+ AHP Radeon 780M (`0x1002:0x15bf` / `0x1002:0x1900`, 4 GiB UMA, 120 Hz CSOT eDP, 50 W STAPM) behavior.

### 1.1 Kernel `phx_ctx_recovery` Wiring (`src/phxbringup/`)
- **Scheduler (`core/phx_sched.h`, `core/sched/{recovery,ring,softreset,submit,watchdog}.cpp`)**:
  - Embeds bounded, zero-heap `phx_ctx_recovery_t` directly in `phx::sched::Scheduler` (serialized under `gpuLock`; max stack frame `<= 904 B < 1024 B`).
  - Tracks per-slot `fctx[kDepth]` and `killedCtx`, registers/unregisters contexts via `IOAccelPhxNativeClient` (`ensureVmid`, `clientClose`, `free`) using `phx_ctx_recovery_classify_proc(procName)` (`WindowServer` -> `PHX_CTX_ROLE_COMPOSITOR`).
  - Fast-rejects banned or fail-closed non-compositor contexts in `Scheduler::submit()` before ring emission; `IOAccelPhxNativeClient::doSubmit()` maps banned fast-reject to `kIOReturnAborted` (`-EIO` in userspace).
  - Attributes guilty vs. innocent submissions on watchdog timeouts and soft resets so innocent `WindowServer` frames queued behind a wedged app are never blamed or banned.
  - Stage 4 multi-context soft-reset storm fail-closed valve (`recoveryFailClosed`) forces opt-in GFXOFF off in `PhxBringup::applyTuningInputs()` while keeping `WindowServer` admitted in degraded mode.
- **Fixed `PHX_AMDGPU_CTX_OP_QUERY_STATE2` & Telemetry (`v2/PhxNativeClient.cpp`, `v2/PhxBringupService.{h,cpp}`)**:
  - `doCtx(PHX_AMDGPU_CTX_OP_QUERY_STATE2)` now returns real `AMDGPU_CTX_QUERY2_FLAGS_*` bits (`RESET`, `VRAMLOST`, `GUILTY`) and context role instead of an all-zero stub (keeping `sizeof(phxn_ctx) == 16`).
  - `doQueryInfo()` sets `PHXN_INFO_HUNG` when fail-closed or context-banned and publishes compact recovery summary counters in `reserved[4..7]` (ABI size 192 B unchanged).
  - Publishes read-only IORegistry telemetry (`phx-ctx-recovery-{active,banned,bans-total,fast-rejects,innocent-saves,compositor-graces,fail-closed,fail-closed-trips}`) updated on change without perturbing the pinned 66-row live sysctl table or `kKextBuild = 36`.

### 1.2 `NVMTLDriver` Compositor Resilience & Error Mapping (`src/nmplugin/`)
- **Compositor-Aware Recovery (`nvmtl_ctx_resilience.h`, `nvmtl_vk.c`, `NVMTLObjects.m`)**:
  - Fixes the audited permanent `g_state = -1` lockout in `WindowServer`: when `PHX_CTX_ROLE_COMPOSITOR` encounters a transient reset (`VK_ERROR_DEVICE_LOST`, fence timeout, or missing completion witness), `nvmtl_ctx_resilience_on_vk_failure()` allows bounded recovery (up to 6 transient recoveries per 30 s window, reset on any healthy completion) without permanently disabling `g_state`.
  - If `nvmtl_vk_cmd_begin()` still fails for `WindowServer`, `-[NVMTLCommandQueue commandBuffer]` returns a synthetic error-carrying `NVMTLCommandBuffer` (which fails cleanly on commit with `MTLCommandBufferStatusError`) instead of `nil`, preventing `CoreDisplay` from aborting the desktop session.
  - Non-compositor apps (`APP`, `COMPUTE_MEDIA`, `SYSTEM`) continue to latch down cleanly on device loss / ban and surface `MTLCommandBufferStatusError` + `MTLCommandBufferErrorDeviceRemoved`.
- **Finer Metal Error Mapping & Native Fallback (`nvmtl_completion.h`, `NVMTLObjects.m`)**:
  - Adds `NVMTL_CB_FAULT_TIMEOUT -> MTLCommandBufferErrorTimeout (2)` and `NVMTL_CB_FAULT_PAGE_FAULT -> MTLCommandBufferErrorPageFault (7)`.
  - Wires `-[NVMTLCommandBuffer nvmtlFinishNativeStatus:]` to classify `NVMTL_PM4_ERR_TRANSPORT` as `NVMTL_CB_FAULT_TIMEOUT` and automatically fail closed from opt-in native compute/blit back to RADV after `>= 2` transport failures within 30 s.
  - Re-pinned `tests/test_nmplugin_descriptor_mask.py` `BASELINE_SHA256` after verifying `tools/build34_refresh_descriptor.patch` applies cleanly with unchanged descriptor patch context.

### 1.3 Hardware Generalization Wiring (`PhxBringup` + `PhxAccel`)
- **`PhxBringup` (`v2/PhxBringupService.{h,cpp}`, `v2/build.sh`, `common/phx_vram_policy.{h,c}`)**:
  - Wires `phx_hw_profile_lookup()` at `start()` and publishes read-only IORegistry keys (`phx-hw-profile`, `phx-hw-profile-{family,tier,target,apu,cu,caps}`).
  - Wires `phx_vram_plan_compute_ex()` + `phx_vram_plan_verify_invariants()` alongside `UmaPool::probe()` and publishes read-only `phx-vram-policy-*` properties confirming bit-for-bit parity with the 4 GiB Hawk Point/Phoenix 780M layout (64 MiB pilot at `0x10000000`, 64 MiB top reserve, low-BAR0 console/cursor/FW/VCN windows) while keeping `UmaPool`'s live admission path unchanged.
  - Renamed internal planner macro `PHX_VRAM_POLICY_TMR_OFF` (keeping `PHX_VRAM_TMR_OFF` guarded with `#ifndef`) to avoid macro collision with `PhxNativeABI.h`.
- **`PhxAccel` (`accel/phx_panel_size.h`, `accel/phxfb.cpp`, `src/phxaccel/build.sh`)**:
  - Resolves `phx_machine_quirk_match()` at `PhxAMDFB::start()` from PCI subsystem vendor/device IDs (survives OpenCore SMBIOS spoofing; unknown hosts receive `NULLARC_QUIRK_GENERIC`) and publishes `PhxFBMachineQuirk*` properties.
  - Routes EDID physical dimension lookup through `phx::panelsize::fromEdidWithQuirk()`: valid real EDID dimensions are always trusted, while a `0x0` EDID mm block on the ThinkBook 16 G6+ AHP CSOT `MNG007DA1-J` panel falls back to `344x215 mm` via the quirk table (zero fabricated override on generic hosts or other panels).

---

## 2. Preserved Invariants
- `kKextBuild == 36` (`src/phxbringup/v2/PhxV2Tables.h`).
- Legacy v1 `src/phxbringup/PhxBringup.cpp` untouched.
- Zero `SYSCTL_PROC` handlers returning `EAGAIN` (35).
- Wave32 compute interlock (`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST=cswave32`, scoped `NVMTL_ALLOW_NN`) completely untouched.
- Protected out-of-scope trees (`tools/stage3_air_nir_poc/**`, `.github/**`, `tools/nullarc_ctl/**`, `tools/nullarc_power_profile.py`, `tools/recovery-rescue.sh`, `tools/nullarc_compat_matrix.py`) untouched.

---

## 3. Offline Verification Matrix

All checks executed strictly offline (`nice -n 15 make -j2 ...`):
- `test-phase2-integration` (ASan+UBSan): scheduler guilty ban + compositor immunity + `QUERY_STATE2` + storm fail-closed valve + NVMTL compositor recovery + hardware profile / VRAM parity + PhxAccel quirk-driven panel size.
- `test-core`, `test-vcn`, `test-hw-gen`, `test-ctx-recovery`, `test-gfxoff-sdma0`, `test-display`.
- `test-native-compute-backend`, `test-native-blit`, `test-nmplugin-descriptor-mask`, `test-nmplugin-device-loss`, `check-nmplugin-compile`, and full `src/nmplugin/build.sh` bundle link check.
- `kext-v2-compile` and `kext-v2-bundle` (`kKextBuild == 36`, K1-K5 audit PASS, max stack frame `904 B <= 1024 B`, 0 C++/STL runtime imports, all 395 imports exported by live `BootKernelExtensions.kc`).
- `src/phxaccel/build.sh` (`PhxAccel.kext` compile + link + ad-hoc sign).
- `python3 -B .github/scripts/privacy_audit.py --diff origin/main` (0 violations).
