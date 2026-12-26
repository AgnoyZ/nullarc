# Item 320 — UU Remote host VCN encoder selection (offline status)

Status: **offline implementation and CPU-only validation complete; live session acceptance
not performed.** No live files, trust manifests, kexts, settings, apps, or GPU workloads
were touched.

## Evidence

- Active UU host session (read-only telemetry): `UURemoteServer` captures the local display
  through ScreenCaptureKit (1280x800 at pointPixelScale 2.0) and requests a 1728x1080
  VideoToolbox compression session. `VTEncoderXPCService` ran at roughly 104-120% CPU while
  `debug.phx_vcn_encodes` stayed 0 across repeated samples (21:13 through 21:19:52 local
  time); `debug.phx_vcn_decodes` stayed flat at 8268 (historical system-wide total).
- Unified log from the same session showed `VideoProcessing` diagnostics at 20:42:14,
  20:44:48, 20:47:05, 20:47:36 and 21:03:59 local time:
  `VCPRateControlSession (1728x1080): Hardware support is not available`,
  `Low latency RC mode requires hardware encoder`, then `VT-CS signalled err=-12902`.
  The macOS SDK defines `-12902` as `kVTParameterErr`.
- Offline CPU-only mock-transport runs reproduce the same VideoProcessing rejection even
  when the VCN encoder is registered: `-12902` occurs before the encoder factory is
  selected. For HEVC the VCP log says `hvc1 is not supported on x86`. This is an x86
  VideoProcessing boundary, not an encoder-plugin parameter check, and not `strict_sync`.
- The fallback (non-LTRC) session was missing the VCN encoder in UU's processes: the
  static `/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle` previously declared only
  `com.apple.videotoolbox.videodecoder` entries, so a process that did not load
  NVMTLDriver/libnmxvt before VideoToolbox initialization had no VCN encoder entry for
  VideoToolbox selection. In-process probes bypassed this by calling `NVEncVT_Register`
  directly.
- UURemoteServer does use NVMTL (newCommandQueue, submit census, surface upload), so its
  `strict_sync` app profile is active. No evidence links `strict_sync` to the LTRC
  failure; it was left unchanged.

## Changes

- `src/vcn_plugin_bundle/Info.plist.in`: adds two static `com.apple.videotoolbox.videoencoder`
  CMClassImplementations entries (`avc1`, `hvc1`) to the existing bundle, using
  `PhxVcnVideoEncoder_CreateInstance` with `VTIsHardwareAccelerated = true` and the bundle
  rating. Decoder entries remain exactly the original five clear codecs.
- `src/vcn_plugin_bundle/phx_vcn_cm_plugin.c`: adds `PhxVcnVideoEncoder_CreateInstance`,
  mirroring decoder gate/process/root-owned-provider checks and failing closed with
  `kVTCouldNotFindVideoEncoderErr` (`-12908`) for unsupported codecs, disabled gates,
  WindowServer, or missing provider/symbol.
- `src/nmplugin/phxvcnvt_encoder.mm` + `phxvcnvt.h`: export
  `PhxVcnVtCreateEncoderInstance` as the direct factory target for the static bundle,
  sharing the existing `createEncoderInstance` / `NVEncVT_Register` encoder object and
  fail-closed ABI check.
- Release tooling and tests: `libphxvcnvt.dylib` export surface is now 19 symbols; release
  verifiers accept/require the two hardware encoder entries and the encoder factory export
  while keeping the manifest schema (`nullarc-release-manifest/2`) and default trust image
  list unchanged.

## What is proven offline

- `make -j1 test-vt` passes for both normal and ASan/UBSan `libphxvcnvt.dylib`, including:
  - H.264 and HEVC selection/property logic at 1728x1080 and 1920x1080 through real
    `VTCompressionSession` with the CPU mock transport.
  - Isolated `--forced-fallback` process: LTRC request fails `-12902` (no factory or
    mock-transport call), then the normal fallback session selects the VCN encoder and
    encodes one mock frame for H.264 and HEVC separately.
  - Isolated `--no-register-discovery` process: no `NVEncVT_Register`, no direct factory
    call; LTRC returns `-12902` and the hardware fallback fails closed with no factory,
    transport or leaked encoder objects.
  - Static factory contract, unsupported codec/null/disabled-provider failures, and
    `NVMTL_VCNVT=0` isolation.
- `tests/test_vcn_video_plugin_bundle.py` checks the static plist/exports, fail-closed
  factory paths (including a root-owned provider without the expected symbol), and the
  staged discovery boundary (`test_09`).

## What remains unproven (requires live installation acceptance)

- **Stock static discovery/factory reach cannot be exercised offline without installing
  the bundle into `/Library/Video/Plug-Ins`.** `test_09` places a uniquely identified copy
  of the staged bundle under a temporary `HOME/Library/Video/Plug-Ins` and app-bundle
  `Contents/PlugIns`, `Contents/Library/Video/Plug-Ins`, and `Contents/Resources`; a fresh
  `VTCopyVideoEncoderList` process with `NVMTL_VCNVT=0` does not list any staged encoder ID.
  Therefore VideoToolbox's discovery of the new encoder entries from the real
  `/Library/Video/Plug-Ins` path, and actual factory invocation in `UURemoteServer` or
  `VTEncoderXPCService`, remain unverified until an owner-approved staged deployment.
- The x86 VideoProcessing LTRC rejection (`-12902`) is expected to persist even after
  deployment; acceptance should verify that UU's *fallback* non-LTRC session uses VCN
  hardware encode, not that LTRC itself becomes available.
- Missing `NVEncVT_Register` is not the same as missing static discovery: UU's live
  fallback path in `VTEncoderXPCService` is expected to rely on the static entries, which
  cannot be observed without installation.

## Staged rollback and real-session acceptance plan (owner-approved only)

1. Stage rebuilt/signed `libphxvcnvt.dylib` (19 exports) and
   `PhxVcnVideoDecoder.bundle` (5 decoders + 2 hardware encoders) in a temporary staging
   directory; verify plist, exports, codesign, and privacy checks.
2. With explicit owner approval, atomically replace the staged library/bundle in the
   existing NullArc plugin path (never overwrite or sign the live driver bundle in place),
   regenerate `NMTrustList.kext` via `tools/security/gen-cdhash-manifest.py
   --video-plugin-bundle ... --emit-trust-list-kext`, and rebuild AuxKC preserving all
   existing AuxKC kexts. Do not alter EFI/NVRAM/SIP/AMFI or restart services as part of
   offline work.
3. Acceptance: start an owner-approved UU host session at 1728x1080 and 1080p for H.264
   and HEVC separately, and record before/after `debug.phx_vcn_encodes`,
   `debug.phx_vcn_decodes`, `debug.phx_vcn_errors`, `debug.phx_vcn_resets`,
   `UURemoteServer` and `VTEncoderXPCService` CPU, and UU-reported FPS/latency. Pass means
   VCN encode delta > 0, VCN errors/resets unchanged at 0, no encoder leak, and lower
   `VTEncoderXPCService` CPU; if `VT-CS -12902` still appears, confirm the subsequent
   fallback session is the one using VCN hardware encode.
4. Rollback: restore the prior library and bundle from staged backups, regenerate
   `NMTrustList.kext` with default flags (no video plugin opt-in), rebuild AuxKC preserving
   all existing kexts, and confirm VCN counters return to baseline with no new faults.
