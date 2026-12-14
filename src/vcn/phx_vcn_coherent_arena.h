//
//  phx_vcn_coherent_arena.h — live-pool-aware sizing for the coherent all-MC arena.
//
//  In PHXN_VCN_F_COHERENT_MC mode VCN_CTX CREATE takes only the stream geometry, the DPB slot count
//  and the ring size; the kernel derives the arena charge itself (Device::ctxArenaBytes):
//
//      frame  = page_round(coded_width * coded_height * 3 / 2)            // NV12
//               page_round(coded_width * coded_height * 3)                // P010 (10-bit)
//      arena  = 128 KiB stack + 512 KiB context + 4 KiB fw_shared + 4 KiB fence
//               + ring_dwords * 4 + dpb_slots * frame + frame
//
//  The pool the arena is carved from changed in Stage 10A: instead of the 58 MiB PCIe BAR0 residual
//  above the VCN windows (off 0x0C600000, bytes 0x03A00000 — Stage 7A), PhxBringup now backs it with
//  up to PHXN_VCN_MAX_MC_ARENA (128 MiB) of cacheable host system pages and publishes the exact
//  budget as the IORegistry property `phx-vcn-arena-pool-bytes`. The planner therefore takes the live
//  budget as an argument (default PHXN_VCN_MAX_MC_ARENA, clamped to it) and still falls back to the
//  legacy 58 MiB when a caller pins it, so a 58 MiB kernel keeps the old behaviour automatically.
//  The kernel's `frame` is the packed surface size, while the decoder really allocates:
//
//    * one session buffer (128 KiB RDECODE_SESSION_CONTEXT_SIZE + the Mesa hardware context),
//    * embedded message + IT tables, the bitstream (>= 64 KiB), the IB (4 KiB),
//    * (refs + 1) DPB linear surfaces (pitch and height aligned) and one live target surface.
//
//  So `dpb_slots` is not the reference count: it is the arena-sizing knob. This planner mirrors the
//  kernel charge and the client's real high-water mark, then chooses the smallest slot count whose
//  kernel charge covers the client and still fits the live pool. When no such count exists the
//  stream is refused before VCN_CTX CREATE, so an oversized stream fails closed instead of asking
//  the kernel for a create that can only return NoResources, or (worse) silently falling back to the
//  known-unfetchable GPUVM IB path.
//
//  Pure inline C++ with no OS, IOKit or STL dependency: the kext-side formula can be re-derived and
//  the host tests can pin exact byte counts.
//
#pragma once

#include <stdint.h>

#include "phxbringup/PhxVcnABI.h"

namespace phx_vcn {

// Stage 7A live geometry: the coherent all-MC pool left above the VCN windows in the 256 MiB BAR0
// aperture. bytes = 0x10000000 - alignUp(0x0C4A3000, 2 MiB) = 58 MiB. Stage 10A replaces this with
// up to PHXN_VCN_MAX_MC_ARENA of system pages, but the value stays as the legacy cap the planner is
// pinned to when a 58 MiB kernel (or a unit test) asks for it.
constexpr uint64_t kLegacyBar0CoherentPoolBytes = 0x03A00000ull;   // 58 MiB
// The largest coherent arena any kernel may report. Kept equal to the wire ABI bound; the live
// budget is read from IORegistry and clamped to this.
constexpr uint64_t kMaxCoherentPoolBytes = PHXN_VCN_MAX_MC_ARENA;  // 128 MiB
constexpr uint32_t kCoherentArenaRingDwords = 1024u;               // kernel default ring (4 KiB)

// The client-side pieces that live inside that same arena.
constexpr uint64_t kCoherentSessionContextBytes = 128ull * 1024ull;  // RDECODE_SESSION_CONTEXT_SIZE
constexpr uint64_t kCoherentEmbeddedBytes = 4ull * 1024ull;          // messages + IT tables (< 2 KiB)
constexpr uint64_t kCoherentVp9EmbeddedBytes = 3584ull;              // align256(844 + 120) + 2560
constexpr uint64_t kCoherentAv1EmbeddedBytes = 25344ull;             // align256(844 + 3584) + 20736
constexpr uint64_t kCoherentBitstreamFloorBytes = 64ull * 1024ull;   // decoder kMinBitstreamBytes
constexpr uint64_t kCoherentIbBytes = 4ull * 1024ull;                // kIbBufferBytes
constexpr uint64_t kCoherentIoMarginBytes = 64ull * 1024ull;         // page rounding + allocator slack
constexpr uint32_t kCoherentMaxRefs = 16u;                           // H264/HEVC parser DPB slots

inline uint64_t coherentAlignUp(uint64_t value, uint64_t alignment) {
    if (alignment == 0 || value > UINT64_MAX - (alignment - 1ull))
        return 0;   // overflow: the caller treats 0 as "invalid"
    return (value + alignment - 1ull) & ~(alignment - 1ull);
}

// The decode surface geometry the existing decoders allocate (linear NV12/P010).
//   dpb_align = 32 for 8-bit (H.264 and HEVC Main), 64 for 10-bit HEVC Main10.
inline uint64_t coherentSurfaceBytes(uint32_t width, uint32_t height, uint32_t bitDepth,
                                     uint32_t dpbAlign) {
    if (width == 0 || height == 0 || (bitDepth != 8 && bitDepth != 10) || dpbAlign == 0)
        return 0;
    const uint64_t pitch = coherentAlignUp(static_cast<uint64_t>(width) * (bitDepth == 10 ? 2u : 1u),
                                           256ull);
    const uint64_t alignedHeight = coherentAlignUp(height, dpbAlign);
    if (pitch == 0 || alignedHeight == 0)
        return 0;
    const uint64_t luma = pitch * alignedHeight;
    const uint64_t chroma = pitch * (alignedHeight / 2ull);
    if (luma > UINT32_MAX || chroma > UINT32_MAX)
        return 0;
    return coherentAlignUp(luma + chroma, 256ull);
}

inline uint64_t coherentVp9HwContextBytes(uint32_t bitDepth) {
    if (bitDepth != 8 && bitDepth != 10)
        return 0;
    uint64_t bytes = 2304ull * 5ull + 32ull * 2ull * 128ull * 68ull +
                     9ull * 64ull * 2ull * 128ull * 68ull + 8ull * 2ull * 2ull * 8192ull;
    if (bitDepth == 10)
        bytes += 8ull * 2ull * 4096ull;
    return bytes;
}

inline uint64_t coherentAv1HwContextBytes(uint32_t av1Version, uint32_t bitDepth = 8) {
    if ((bitDepth != 8 && bitDepth != 10) ||
        (av1Version != 0u && av1Version != 1u && av1Version != 2u))
        return 0;
    const uint64_t frameCtx = av1Version == 0u ? 22528ull : 20480ull;
    uint64_t ctx = 13ull * frameCtx + 9ull * 64ull * 34ull * 512ull +
                   9ull * 64ull * 34ull * 256ull * 5ull;
    const uint64_t pitch64 = coherentAlignUp(32ull * 68ull, 256ull) * 2ull;
    const uint64_t pitch128 = coherentAlignUp(32ull * 34ull, 256ull) * 2ull;
    const uint64_t lf64 = pitch64 * (coherentAlignUp(1728ull, 64ull) / 64ull);
    const uint64_t lf128 = pitch128 * (coherentAlignUp(3008ull, 64ull) / 64ull);
    const uint64_t maxLf = lf64 > lf128 ? lf64 : lf128;
    if (av1Version == 2u) {
        const uint64_t alignedHeight = coherentAlignUp(4352ull, 64ull) / 64ull;
        const uint64_t superres = alignedHeight * coherentAlignUp((78ull + 2ull) * 3ull * 32ull, 256ull);
        ctx += (maxLf + superres) * 2ull + 68ull * 512ull;
        return ctx;
    }
    const uint64_t superres64 = pitch64 * (coherentAlignUp(3232ull, 64ull) / 64ull);
    const uint64_t superres128 = pitch128 * (coherentAlignUp(6208ull, 64ull) / 64ull);
    const uint64_t output64 = pitch64 * (coherentAlignUp(1312ull, 64ull) / 64ull);
    const uint64_t output128 = pitch128 * (coherentAlignUp(2336ull, 64ull) / 64ull);
    const uint64_t fg64 = pitch64 * (coherentAlignUp(384ull, 64ull) / 64ull);
    const uint64_t fg128 = pitch128 * (coherentAlignUp(640ull, 64ull) / 64ull);
    const uint64_t maxSr = superres64 > superres128 ? superres64 : superres128;
    const uint64_t maxOut = output64 > output128 ? output64 : output128;
    const uint64_t maxFg = fg64 > fg128 ? fg64 : fg128;
    ctx += (maxLf + maxSr + maxOut + maxFg) * 2ull + 68ull * 512ull;
    return ctx;
}

inline uint64_t coherentEmbeddedBytesForCodec(uint32_t codecFourcc) {
    if (codecFourcc == PHXN_VCN_CODEC_VP9)
        return kCoherentVp9EmbeddedBytes;
    if (codecFourcc == PHXN_VCN_CODEC_AV1)
        return kCoherentAv1EmbeddedBytes;
    return kCoherentEmbeddedBytes;
}

// Mesa calc_ctx_size_avc / calc_ctx_size_hevc, byte-for-byte what DecodeSession::open allocates for
// the hardware context. `codecFourcc` is one of PHXN_VCN_CODEC_{AVC1,HVC1,VP9,AV1}.
inline uint64_t coherentHwContextBytes(uint32_t codecFourcc, uint32_t width, uint32_t height,
                                       uint32_t bitDepth, uint32_t refs,
                                       uint32_t av1Version = 1u) {
    if (width == 0 || height == 0 || refs == 0)
        return 0;
    if (codecFourcc == PHXN_VCN_CODEC_VP9)
        return coherentVp9HwContextBytes(bitDepth);
    if (codecFourcc == PHXN_VCN_CODEC_AV1)
        return coherentAv1HwContextBytes(av1Version, bitDepth);
    const uint64_t alignedWidth = coherentAlignUp(width, 16ull);
    const uint64_t alignedHeight = coherentAlignUp(height, 16ull);
    if (alignedWidth == 0 || alignedHeight == 0)
        return 0;
    if (codecFourcc == PHXN_VCN_CODEC_AVC1) {
        const uint64_t widthInMb = alignedWidth / 16ull;
        const uint64_t heightInMb = (alignedHeight / 16ull + 1ull) & ~1ull;
        const uint64_t perRef = coherentAlignUp(widthInMb * heightInMb * 192ull, 256ull);
        return perRef == 0 ? 0 : perRef * refs;
    }
    if (codecFourcc != PHXN_VCN_CODEC_HVC1)
        return 0;
    if (bitDepth == 10) {
        const uint64_t widthInCtb = (alignedWidth + 63ull) >> 6;
        const uint64_t heightInCtb = (alignedHeight + 63ull) >> 6;
        const uint64_t ctxRow = coherentAlignUp(widthInCtb * 16ull * 16ull, 256ull);
        const uint64_t maxMbAddr = (alignedHeight + 255ull) / 256ull;
        const uint64_t cmBuffer = ctxRow * heightInCtb * refs;
        const uint64_t dbLeftTileCtx = (4096ull / 16ull) * (32ull + 16ull * 4ull);
        const uint64_t dbLeftTilePxl = 2ull * (maxMbAddr * 2ull * 2048ull + 1024ull);
        return cmBuffer + dbLeftTileCtx + dbLeftTilePxl;
    }
    const uint64_t widthInCtb = (alignedWidth + 255ull) / 16ull;
    const uint64_t heightInCtb = (alignedHeight + 255ull) / 16ull;
    return widthInCtb * heightInCtb * 16ull * refs + 52ull * 1024ull;
}

inline uint32_t coherentDpbAlignment(uint32_t codecFourcc, uint32_t bitDepth) {
    if (codecFourcc == PHXN_VCN_CODEC_VP9 || codecFourcc == PHXN_VCN_CODEC_AV1)
        return 64u;
    if (codecFourcc == PHXN_VCN_CODEC_HVC1 && bitDepth == 10)
        return 64u;
    return 32u;
}

// The kernel's Device::ctxArenaBytes: the exact byte count VCN_CTX CREATE charges for this input.
inline uint64_t coherentKernelArenaBytes(uint32_t width, uint32_t height, uint32_t bitDepth,
                                         uint32_t dpbSlots,
                                         uint32_t ringDwords = kCoherentArenaRingDwords) {
    if (width == 0 || height == 0 || (bitDepth != 8 && bitDepth != 10))
        return 0;
    const uint64_t pixels = static_cast<uint64_t>(width) * height;
    uint64_t frame = (bitDepth == 10) ? pixels * 3ull : (pixels * 3ull) / 2ull;
    frame = coherentAlignUp(frame, 4096ull);
    if (frame == 0)
        return 0;
    const uint64_t slots = dpbSlots ? dpbSlots : 1ull;
    if (slots > UINT64_MAX / frame)
        return 0;
    const uint64_t ring = ringDwords ? ringDwords : kCoherentArenaRingDwords;
    const uint64_t fixed = 128ull * 1024ull + 512ull * 1024ull + 4096ull + 4096ull + ring * 4ull;
    return fixed + slots * frame + frame;
}

// The decoder's real high-water allocation inside the arena, for `refs` reference frames:
//   session context + hw context + embedded + bitstream + IB
//   + (refs + 1) DPB surfaces + one live target surface + an alignment/allocator margin.
inline uint64_t coherentClientArenaBytes(uint32_t codecFourcc, uint32_t width, uint32_t height,
                                         uint32_t bitDepth, uint32_t refs,
                                         uint32_t ringDwords = kCoherentArenaRingDwords) {
    if (refs == 0 || refs > kCoherentMaxRefs)
        return 0;
    if ((codecFourcc == PHXN_VCN_CODEC_VP9 || codecFourcc == PHXN_VCN_CODEC_AV1) && refs > 8u)
        return 0;   // VP9/AV1 carry an eight-slot reference frame map
    const uint32_t align = coherentDpbAlignment(codecFourcc, bitDepth);
    const uint64_t surface = coherentSurfaceBytes(width, height, bitDepth, align);
    const uint64_t hwCtx = coherentHwContextBytes(codecFourcc, width, height, bitDepth, refs);
    if (surface == 0 || hwCtx == 0)
        return 0;
    const uint64_t buffers = kCoherentSessionContextBytes + hwCtx +
                             coherentEmbeddedBytesForCodec(codecFourcc) +
                             kCoherentBitstreamFloorBytes + kCoherentIbBytes +
                             static_cast<uint64_t>(refs + 1ull) * surface + surface +
                             kCoherentIoMarginBytes;
    (void)ringDwords;
    return buffers;
}

// Chooses the DPB slot count to put in VCN_CTX CREATE. Returns 0 when the stream cannot fit the
// pool with any slot count in 1..PHXN_VCN_MAX_DPB — the caller must fail closed.
//
// `poolBytes` is the live coherent arena budget: the kernel's `phx-vcn-arena-pool-bytes` property
// when it is readable, otherwise PHXN_VCN_MAX_MC_ARENA. Values above the wire bound are clamped; a
// budget below 1 MiB is treated as invalid and refuses every stream rather than planning an arena
// the kernel cannot possibly back.
//
// The kernel charges `dpb_slots + 1` frame-sized units; the decoder holds `refs + 1` DPB surfaces and
// one target, so `refs + 1` is the natural floor. Slots are raised only until the charge covers the
// client's hardware context, messages, bitstream and alignment margin.
inline uint32_t coherentDpbSlotsForStream(uint32_t codecFourcc, uint32_t width, uint32_t height,
                                          uint32_t bitDepth, uint32_t refs,
                                          uint64_t poolBytes = kMaxCoherentPoolBytes,
                                          uint32_t ringDwords = kCoherentArenaRingDwords) {
    if (poolBytes < (1ull << 20))
        return 0;
    if (poolBytes > kMaxCoherentPoolBytes)
        poolBytes = kMaxCoherentPoolBytes;
    if (refs == 0)
        refs = 1;
    if (refs > kCoherentMaxRefs)
        return 0;
    if (poolBytes < coherentKernelArenaBytes(width, height, bitDepth, 1u, ringDwords))
        return 0;
    const uint64_t need = coherentClientArenaBytes(codecFourcc, width, height, bitDepth, refs,
                                                   ringDwords);
    if (need == 0 || need > poolBytes)
        return 0;
    for (uint32_t slots = refs + 1u; slots <= PHXN_VCN_MAX_DPB; slots++) {
        const uint64_t charge = coherentKernelArenaBytes(width, height, bitDepth, slots, ringDwords);
        if (charge == 0 || charge > poolBytes)
            break;
        if (charge >= need)
            return slots;
    }
    return 0;
}

} // namespace phx_vcn
