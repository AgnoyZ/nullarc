# Item 320 — UU Remote host VCN encoder selection (offline status)

Status: **offline implementation, owner-approved staged deployment, live diagnosis, and
late-registration fix complete; live re-acceptance is still pending a rebuilt deployment.**
The original static encoder-plugin entries did not register on macOS 26 x86_64; see the
follow-up section for the isolated evidence and the fix in `NVEncVT_Register`.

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


## Follow-up: live deployment result, root cause isolation, and late-registration fix

After the owner-approved staged deployment and reboot, the live host had the 20-entry
`NMTrustList` active (`debug.nmtrust_hashes=20`), all five AuxKC members intact, health PASS
8/8, and zero VCN error/reset/fault counters. During an active UU host session (ScreenCaptureKit
1280x800 at scale 2 -> 1728x1080, 03:10:23 through 03:12:41), 13 five-second samples kept
`debug.phx_vcn_encodes=0` (delta 0 at every point), `decodes=2`, errors/resets 0; `VTEncoderXPCService`
CPU was 63-78% and it loaded AppleH264SW, while the VCN library was not mapped. Logs showed the
expected LTRC rejection `-12902` (`Hardware support is not available` / `Low latency RC mode
requires hardware encoder`) followed by software fallback, plus three startup
`VTVideoEncoderSelection` / `VT-CS` `-12908` errors in `UURemoteServer`.

Isolated fresh-process checks separated the failure modes:

- `VTCopyVideoEncoderList` first call returns 15 stock software encoders and no NullArc entries;
  a second call returns 18 with the three dynamically registered NullArc encoders
  (`org.nullarc.phxvcnvt.encoder.avc`, `...hevc`, plus the HEVC-with-alpha alias).
  `NVMTL_VCNVT=0` keeps all passes at 15. `VTCopyVideoDecoderList` similarly shows only dynamic
  NullArc decoders (5 on pass 0, 11 after warm-up); none of the static
  `org.nullarc.phxvcnvt.plugin.*` IDs from `PhxVcnVideoDecoder.bundle` appear for either decoder or
  encoder entries, even with `PHXVCNVT_NO_ENCODER=1` disabling dynamic encoder registration.
- When NVMTLDriver maps before `VTCompressionSessionCreate` (for example an explicit
  `MTLCreateSystemDefaultDevice()` first), default and `RequireHardwareAcceleratedVideoEncoder`
  H.264/HEVC sessions select `org.nullarc.phxvcnvt.encoder.*` with hardware=true in-process and
  call the VCN factory once; no new VTEncoderXPCService is spawned.
- In a fresh process with no prewarm, default/EnableHW sessions select Apple software encoders
  and `RequireHardware` or an explicit NullArc `EncoderID` returns `-12908`;
  LTRC+RequireHardware returns `-12902` before selection. The first VideoToolbox call can map
  NVMTLDriver inside `VTCompressionSessionCreate`; the `insideCompressionSessionCreate()` guard
  made `NVEncVT_Register` return `-12908` without registering, and `NVMTLDriver`'s one-shot
  `NMXVT_Register` never retried, so later UU sessions had no VCN encoder. Passing
  `PHXVCNT_LATE=1` (the existing opt-in) made registration survive and the next session select
  the VCN encoder while the first in-create attempt still failed.
- Original guard rationale (upstream `nullmoth/nvidia-macos-driver` `vendor/nvenc/vt/nvencvt.c`,
  T7.06): VideoToolbox enumerates Metal devices while creating a session, loading the driver
  plugin inside the first `VTCompressionSessionCreate`. That first session already selected
  Apple's encoder; registering our encoders for the next session can mix Apple's parameter sets
  from a first parameter-set session with our slices from a second frame-encoding session
  (ffmpeg's two-session pattern produced undecodable files). The guard therefore protects generic
  processes from an Apple -> VCN encoder switch. Simply removing it was rejected after this
  review; the fix below restores the guard and scopes only the exact UU host processes.

Static bundle control and signing note: `fs_usage` shows VideoToolbox traverses
`/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle` (a symlink into PhxGPU), reads its
`Info.plist`, executable, and code-signature files, but never maps or registers its static entries.
The same bundle's decoder entries are also absent, so this is a bundle-level registration omission,
not an encoder-only rejection. The plugin is ad-hoc signed (Security flags=2, no platform
identifier), while stock plugins are Apple-platform signed (flags=0, platform identifier 26) and
pass an `anchor apple` requirement; the plugin fails that requirement (`-67050`). Basic
`SecStaticCodeCheckValidity` returns 0 for both, and the AMFI `-423` message alone is not proof of
the registry omission. Public VideoToolbox headers expose no third-party encoder plug-in
registration API; MediaExtension covers third-party video decoders, not encoders. Removing the
static-path dependency from the live encoder path is therefore the project-side fix; future
static plug-in support would require an Apple-supported signed mechanism.

Fix and regression:

- `src/nmplugin/phxvcnvt_encoder.mm`: restored `insideCompressionSessionCreate()` and added an
  exact single-name exception for `UURemoteServer` only (no wildcards, `all`, or `1`). The
  generic `VTEncoderXPCService` is intentionally not allow-listed: it is a shared system service
  whose process name does not identify its client application, and the UU host path with
  `UURemoteServer` registration needs no new encoder XPC process. Every generic/XPC process keeps
  the upstream `-12908` refusal so the first/next-session encoder switch cannot happen.
- `tests/test_phx_vcn_vt_enc_session.mm` production-late modes +
  `tests/test_vcn_vt_late_registration.py` (removed the earlier synthetic same-name-stack hook
  test): each independent child process loads `libphxvcnvt.dylib`, injects the CPU mock transport,
  and uses real `VTCompressionSessionCreate` calls. A probe `VTVideoEncoder` registered through
  `VTRegisterVideoEncoderWithInfo` is requested by explicit `EncoderID`; VideoToolbox invokes its
  factory inside the real create call, which runs the production one-shot `NMXVT_Register(1500)`
  from that real call chain (no synthetic function name). Subprocesses run with 45-second
  timeouts in the Python driver:
  - Allowed process name `UURemoteServer`: late registration succeeds (`actual_register_calls=1`),
    then first/subsequent automatic (nil spec), explicit `EncoderID`, EnableHardware, and
    RequireHardware sessions select `org.nullarc.phxvcnvt.encoder.avc|hevc` at 1728x1080 and
    1920x1080, encode through the CPU mock transport, and pass the existing multi-frame/P010/
    sync/error matrices. Both LTRC-only and LTRC+RequireHardware return `-12902` before
    selection, and the following normal nil-spec automatic session selects VCN and encodes.
    Encoding uses VCN only here; no VTEncoderXPCService is spawned. The first successful session
    per codec/geometry defines the parameter-set baseline and all later sessions at that geometry
    produce identical SPS/PPS/VPS bytes. Duplicate `NMXVT_Register` calls, 8-thread concurrent
    registration, 4-thread concurrent in-create registration, and transport-removal fallback
    (factory declines, Apple encoder selected, mock untouched) all complete with
    `PhxVcnVtLiveEncoderObjects()==0` and no unexpected factory calls.
  - Generic processes `ffmpeg`, `all`, `1`, `*`, and `VTEncoderXPCService`: late one-shot
    registration is refused (`is_registered=0`, no factory/mock calls). In the XPC-name negative
    case, pre-registration default sessions use Apple's encoder and the post-trigger default
    sessions remain on Apple (no Apple -> VCN switch); RequireHW/explicit NullArc fail `-12908`,
    and LTRC returns `-12902` with an unchanged Apple fallback.
- Evidence boundary: the offline harness deliberately does not load the live `NVMTLDriver`/
  Metal device or run live GPU work; it reproduces the production one-shot registration entry on
  the real VideoToolbox create call chain with a probe encoder factory and CPU mock transport.
  Process names are set with `setprogname()` in the children to exercise the name allowlist; that
  is a name-level simulation, not proof of the real XPC service identity or client application.
  Actual `UURemoteServer` first-session ordering and real UU/XPC behavior after the next staged
  deployment still need the owner-approved live acceptance run.
- Live re-acceptance still requires deploying rebuilt byte-identical `libphxvcnvt.dylib`,
  `libnmxvt.dylib`, and `libnvencvt.dylib` copies through the standard staged trust/AuxKC path
  and running a fresh active UU session; the static bundle path did not register on the
  observed macOS 26 x86_64 host.

## r3 hardware-encode picture-corruption follow-up (padding/stride)

Field observation (read-only; no desktop capture or real stream saved): after the r3 reboot
(boottime `1798335769`, active kernel `debug.nmtrust_hashes=22`), an active UU host session ran
through `UURemoteServer` PID 1976 with the deployed r3 `libphxvcnvt`/`libnmxvt` (`59d5f11d...`).
A 62.61 s sample (`2026-12-27T01:51:06.273Z`–`01:52:08.888Z`) recorded `debug.phx_vcn_encodes`
1001 -> 2459 (delta 1458, ~23.3/s), `decodes=2`, `ctx_active=1`, all VCN/PM/hang/reset/UMA/zc
fault counters 0, and no `VTEncoderXPCService` process. `UURemoteServer` CPU was 12.2–23.1%
(avg 16.9%); the server mapped the r3 `NVMTLDriver.bundle` + `libnmxvt.dylib`, held active
`IOAccelPhxNativeClient` contexts, and its `IOSurface` mappings (~2736 KiB each) are consistent
with an inferred 1728x1080 NV12 input; the UU host has no visible window, and its streamer logs
are binary, so client-visible FPS/latency and the source capture API were not directly readable.
System unified logs showed no VCN error/reset/timeout lines. The owner reported localized green
and grey regions in the real UU picture; that visual symptom is owner-reported, not captured here.

First likely corruption stage in the deployed r3 path: the VT pixel-buffer -> VCN input-surface
copy in `src/vcn/phx_vcn_enc_session.cpp:copyInputFrame` / `convertBgraToNv12`. For 8-bit NV12
and BGRA the destination VCN input pitch is 256B-aligned (`1728 -> 1792`, `1920 -> 2048`), but
the code edge-filled only to `alignedWidth` and copied bottom rows only `alignedWidth` bytes.
Bytes `[width, inputPitch)` on every row (including the aligned bottom rows) therefore retained
uninitialized/poisoned memory. The P010 path already filled the full `inputRowBytes`. This is
consistent with right/bottom border prediction reading non-edge samples (zero/stale UV/Y can
appear green/grey) while leaving capture, plane base offsets, crop units, synchronous frame
reuse, DPB/reference indices, and parameter sets otherwise unchanged. The exact VCN hardware
read of those padding bytes is an inference from the code/contract; the uninitialized padding
itself is confirmed by the offline regression.

Fix: fill the complete destination luma/chroma row stride with deterministic edge replication
for NV12 and BGRA (and copy full bottom rows) in `phx_vcn_enc_session.cpp`; P010 behavior is
unchanged. Regression `tests/test_phx_vcn_enc_session.cpp` now uses poisoned allocations
(`0xA5`), self-made 8-bar color patterns plus moving 96x96 blocks and localized partial-update
frames for H.264/HEVC at 1728x1080 and 1920x1080 (NV12 video/full range, BGRA video/full range,
4 frames/case, P frames after the initial IDR). An independent reference reads every visible and
padding sample of the prepared VCN input surface frame-by-frame; the test fails on the pre-fix
code at the first poisoned padding byte and passes after the fix.

## Follow-up after r4 visual testing

The owner still saw green and grey regions with the padding fix loaded. The CPU reference
above checks the prepared bytes. Two more errors affect how the hardware reads them and
how a decoder interprets the output.

* The VCN ENC_PARAMS input pitches count elements of each plane. NV12 has one Y byte
  per pixel and two bytes per UV pair. At width 1728, the 1792-byte stride therefore
  needs pitches 1792 and 896. Using 1792 for both skips alternate chroma rows and
  addresses data past the end of the UV plane. P010 similarly uses two and four bytes
  per element. The change leaves the reconstruction buffer and CPU byte strides alone.
* The HEVC SPS must describe the transform splits emitted by VCN. The path from a
  64x64 coding tree block to 4x4 transforms needs depth 4 for inter and intra. Signalling
  depth 1 changes which split flags the decoder reads. On the same 1920x1080 HEVC
  NV12 stream after the pitch correction, changing only the SPS reduced the last two
  frames' mean absolute UV errors from 15.675 and 22.281 to 0.009 and 0.012.

The offline session test now reconstructs UV addresses from the submitted command,
checks row stride and plane bounds, and parses the Main and Main10 SPS depths.

### Isolated hardware measurements

With UU idle, encode generated BT.709 bars, moving blocks and local updates via the real
VCN transport. Decode Annex B with FFmpeg's software h264/hevc decoders, hardware
acceleration disabled, one thread, error exit enabled. Compare each visible NV12 plane
with the generated reference. Errors below are in 8-bit sample units. The r4 H.264
1728x1080 NV12 first frame had a lower-half UV mean absolute error of 114.631.
With the corrected pitches it measured 0.000 to three decimal places.

| Low-latency test at 60 fps nominal | Frames | Max frame Y MAE | Max frame UV MAE |
| --- | ---: | ---: | ---: |
| QP 20, AVC and HEVC, 1728/1920 x 1080, NV12 and BGRA, four frames per case | 32 | 0.250 | 0.012 |
| CBR and VBR, 4 Mbps target, AVC and HEVC, 1728x1080 NV12, 12 frames per case, GOP 10 | 48 | 0.007 | 0.092 |

All 80 frames decoded at the expected size with no zero-valued chroma bytes on these
patterns. P010 has offline coverage only. These tests used generated inputs and a local
build. UU client picture quality still requires a new installation and visual acceptance.

## Motion follow-up after r5

The UU host loaded r5 after reboot. The owner confirmed normal static images but still
observed ghosting, stale regions or tearing during motion. The remaining symptom has
not been attributed to any specific stage of screen capture, encoding or delivery.

An idle-window experiment used a generated scrolling pattern inside a moving window
at 1728x1080, NV12, 30 fps nominal, 4 Mbps VBR, 32 frames per codec. With an intact
stream, independent software decoding showed no complete changed tile closer to the
previous input than the current one. This check compared mean absolute differences
on complete 16x16 luma and 16x8 interleaved chroma tiles where consecutive inputs
differed by more than 20 sample levels on average. It cannot exclude sub-tile errors.

Removing the ninth picture (a P frame) from the synthetic Annex B stream produced
a different last frame for AVC and only eight decoded pictures for HEVC. In a second
run with an IDR at zero-based index 15, dropping the same P frame produced 31 AVC
and 25 HEVC pictures. For each codec the last 17 decoded NV12 frames matched its own
intact control byte for byte. This experiment tests recovery after deliberate loss.
It provides no evidence of actual packet loss on the UU connection.

The VideoToolbox wrapper previously ignored the time limit when a frame cap was
configured, including the default 60 frames. Mid-stream changes to that frame cap
also failed to reach the active session. The wrapper now honors the two limits
independently, uses presentation timestamps for elapsed time, and restarts the
reference chain after a local delivery failure. The public VT mock tests exercise
variable timestamps, forced keyframes, changing limits and a missing slice. The
existing default cadence is unchanged. The driver cannot observe downstream packet
loss directly. Client motion quality needs separate testing with the updated wrapper.
