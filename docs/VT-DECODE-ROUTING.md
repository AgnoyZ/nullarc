# VideoToolbox selection audit and offline routing candidate

Scope: item #36, on top of PR #51 (VCN 4.0.2 H.264 / HEVC Main / Main10 decode). Date: 2026-12-09.
This document records whether the existing VCN decode outputs can be selected by
`VTDecompressionSession`, and what the bounded offline candidate in `src/vcn/phx_vt_routing.*`
does and does not prove. Nothing here was run against VideoToolbox, a GPU, a kext or a display.

## The question

Can an application's `VTDecompressionSession` be routed to the VCN 4.0.2 decoders that PR #51
already implements, and receive their NV12 / P010 frames as `CVPixelBuffer`s?

Short answer: the **pixel output contract is compatible**, but the existing decode path **cannot be
selected as it stands**. There is no VT plug-in for VCN, and the transport it would need is
unavailable from the process VideoToolbox uses.

## What the existing stack produces

| Property | H.264 (High 320x240 / 1080p measured) | HEVC Main | HEVC Main10 |
|---|---|---|---|
| Profile coverage | Baseline / Main / High, 8-bit 4:2:0 | Main, 8-bit 4:2:0 | Main10, 10-bit 4:2:0 |
| Output | NV12, linear, 256-byte rows | NV12 | P010 (`x420`), or dithered NV12 |
| Coded height alignment | 32 | 32 | 64 |
| Chroma | immediately after luma, same pitch | same | same |
| Crop | SPS `CropRect`, applied on readback | same | same |
| Ordering | display order after POC reordering | same | same |
| Timestamps | decorator carries `poc` / `decodeOrder`, **not PTS** | same | same |

`makeLinearNv12Surface` / `makeLinearP010Surface` already generate exactly the geometry that
`CVPixelBufferGetBaseAddressOfPlane` + `CVPixelBufferGetBytesPerRow` expose: a 256-byte-aligned
luma row, a chroma plane at a 256-byte offset, and a coded height rounded to 32/64. The candidate's
`PixelBufferPlan` reproduces those numbers and checks them against the same formulas.

## What VideoToolbox requires

- A decoder registered with `VTRegisterVideoDecoderWithInfo` for `avc1` / `hvc1`, or an equivalent
  decoder extension. The plug-in must live in the process VideoToolbox uses; for sandboxed apps
  that is `VTDecoderXPCService`, not `WindowServer`. `nmplugin` already demonstrates the private
  registration call for NVIDIA (`src/nmplugin/NVMTLDevice.m`).
- A factory that can create a decoder for a `CMVideoFormatDescription`, including profile, bit
  depth, chroma format and dimensions, and that declines formats it cannot handle so VT can fall
  back. Registration metadata carries `VTIsHardwareAccelerated` and `VTRating`; the session can
  require hardware.
- Decoded frames returned as `CVPixelBuffer`s with pixel formats `420v` (NV12) or `x420` (P010),
  stable plane bases/strides, a clean aperture, and the input PTS on each output.
- A decoder that stops cleanly on error, releases everything it owns, and never calls back with a
  frame after a flush/seek or after an error.

## Where selection fails today

| Blocker | Detail |
|---|---|
| No VT plug-in | There is no bundle/factory that calls `VTRegisterVideoDecoderWithInfo` for VCN, so VT never sees a candidate. |
| Process/privilege | `vcndecode --live` needs root and a PhxBringup started with `phxdebug=1`; `VTDecoderXPCService` and normal apps do not satisfy that. |
| Transport | The live path submits through debug selectors (`READREGS`, `DBG_WRITE_REG`, `DBG_VRAM_WRITE`, ...). There is no kernel-owned VCN ring with per-context VMIDs yet, so an unprivileged decoder process has no legal path to the engine. |
| Pixel buffer backing | Existing frames live in the decode arena and are CPU-read back. A VT plug-in would have to copy them into CVPixelBuffers or export the arena as IOSurfaces; neither is implemented or measured. |
| Timestamps | `DecodedFrame` has no PTS. The decoder emits display order with POC; the plug-in would need a decode-order→PTS association. |
| Unsupported profiles | 4:2:2, 4:4:4, 12-bit, VP9 and AV1 are not parsed, so those format descriptions must fall back. |

So the existing decoders are **format-compatible** (NV12/P010, 256-byte rows, crop, display order)
but **not selectable** by `VTDecompressionSession` without a plug-in plus an unprivileged kernel
transport. The candidate below is deliberately limited to the part that can be exercised offline.

## The offline candidate

`src/vcn/phx_vt_routing.{h,cpp}` has no dependency on VideoToolbox, CoreVideo, IOKit or hardware.
It models:

1. **Registration and profile routing.** `Registry` holds `DecoderRegistration` entries (codec,
   profile mask, maximum bit depth, dimensions, hardware flag, rating, output format, factory).
   `addVcnDecoderSet` registers the three decoders the stack can back today:
   `avc1` Baseline/Main/High 8-bit → NV12, `hvc1` Main 8-bit → NV12, `hvc1` Main10 10-bit → P010.
   Selection is deterministic: hardware first, then higher rating, then exact bit depth, then the
   natural output format, then registration order. Every miss returns a specific fallback reason
   (`codec-not-registered`, `profile-not-supported`, `bit-depth-not-supported`,
   `dimensions-out-of-range`, `pixel-format-not-supported`, `invalid-format`).

2. **NV12 / P010 pixel-buffer plans.** `computePixelBufferPlan` reproduces the existing linear
   geometry (256-byte rows, 32/64 coded-height alignment, chroma offset), carries the SPS crop, and
   rejects impossible combinations (P010 for H.264/8-bit, odd 4:2:0 geometry, overflow).
   `fillPixelBufferPattern` writes deterministic frame content for fixtures and leaves alignment
   padding zero.

3. **Session routing with generations.** `Session` creates a backend through the selected
   registration, decodes synchronously, and queues outputs. A generation token is stamped on every
   input and output. `seek()` flushes, bumps the generation and drops queued output;
   `reconfigure()` routes a new format, releases the old backend, bumps the generation and either
   starts a new backend or cleans up and becomes `Faulted`. `decodeAtGeneration()` refuses frames
   from before a seek, and `popFrame()` can never return an output tagged with an old generation,
   even if a backend produces one late.

4. **Sticky failure cleanup.** A failed configure, decode, flush, invalid plan or malformed output
   releases the backend, drops the queue and leaves the session `Faulted`. `close()` is idempotent.

The backend interface is the seam a real VT plug-in would implement:
`configure(format, plan)`, `decode(encodedFrame, outputFrame)`, `flush()`, `release()`. Tests use a
deterministic `MockBackend`; a macOS adapter can later wrap `VideoDecoder`/`DecodeSession` and
return CVPixelBuffer-backed storage without changing the routing policy.

## Test coverage

`tests/test_phx_vt_routing.cpp` (ASan/UBSan, no hardware) covers:

- selection of H.264 High / HEVC Main / HEVC Main10 and each fallback reason;
- hardware-over-software and rating priority, duplicate registration refusal;
- exact NV12 and P010 plan sizes and alignment for known fixtures, crop carry-through, invalid
  geometry and illegal format combinations;
- deterministic NV12/P010 plane content and zero padding;
- session routing to the right registration, bounded queue (`-EAGAIN` before the backend is called),
  output PTS/format/pattern;
- seek: generation bump, backend flush, queued-output count, stale input refused before the
  backend, late stale output dropped, no stale frame ever popped;
- reconfigure: old backend released, new format routed, generation bump, unsupported format
  cleanup with no stale delivery;
- failure cleanup for configure, decode, flush and malformed output; idempotent `close()`.

## What remains unverified

- Real `VTDecompressionSession` creation, hardware-decoder selection, and playback. No VT process,
  application, sample buffer, CVPixelBuffer or IOSurface was involved.
- Registration through `VTRegisterVideoDecoderWithInfo` and loading in `VTDecoderXPCService`.
- Wrapping or copying the VCN arena into `CVPixelBuffer`s, and its cost.
- PTS association through the decoder's display-order reorder queue.
- Any kext, ring, VMID, EFI, NVRAM, sleep or display change.

The next bounded step is a macOS-only plugin shim that registers the three entries and implements
`Backend` with `VideoDecoder` over a transport available to `VTDecoderXPCService` (or an explicit
copy from a privileged helper); that work must be measured on the Firebat and is out of this item.