//
//  phx_vcn_gpuvm_budget.h — Stage 2 dynamic per-BO VCN GPUVM sizing planner (pure inline C++).
//
//  The kernel dynamic mode (PHXN_VCN_F_GPUVM_BO, Stage 1 selectors 130/131) removes the single
//  128 MiB contiguous coherent arena ceiling: every decoder buffer is an independent BO inside the
//  shared 4-level VCN page table, bounded by the kernel quotas:
//    * PHXN_VCN_MAX_BO_BYTES  (512 MiB per BO)
//    * PHXN_VCN_BO_CTX_CAP    (1 GiB per context)
//    * PHXN_VCN_BO_CONN_CAP   (2 GiB per connection)
//  plus the live high-UMA pool budget published as "phx-vcn-gpuvm-pool-bytes" (0 when unknown:
//  the connection quota is the bound). The client high-water arithmetic is identical to the
//  coherent arena planner's codec/surface helpers; only the acceptance bound is dynamic instead of
//  the 128 MiB pool + frame-slot charge. No slot inflation: the kernel receives the exact SPS
//  reference count (dpb_slots no longer sizes a slab).
//
//  Pure inline C++ with no OS, IOKit or STL dependency so the same arithmetic is host-tested and
//  used by the VT plug-in.
//
#pragma once

#include <stdint.h>

#include "phx_vcn_coherent_arena.h"

namespace phx_vcn {

constexpr uint64_t kGpuVmMaxBoBytes = PHXN_VCN_MAX_BO_BYTES;
constexpr uint64_t kGpuVmCtxCap = PHXN_VCN_BO_CTX_CAP;
constexpr uint64_t kGpuVmConnCap = PHXN_VCN_BO_CONN_CAP;
constexpr uint64_t kGpuVmMaxPoolBytes = PHXN_VCN_BO_CONN_CAP;   // clamp / unknown fallback bound
constexpr uint32_t kGpuVmMaxRefs = kCoherentMaxRefs;

inline uint64_t gpuVmSurfaceBytes(uint32_t width, uint32_t height, uint32_t bitDepth,
                                  uint32_t dpbAlign) {
    return coherentSurfaceBytes(width, height, bitDepth, dpbAlign);
}

inline uint64_t gpuVmHwContextBytes(uint32_t codecFourcc, uint32_t width, uint32_t height,
                                    uint32_t bitDepth, uint32_t refs,
                                    uint32_t av1Version = 1u) {
    return coherentHwContextBytes(codecFourcc, width, height, bitDepth, refs, av1Version);
}

inline uint32_t gpuVmDpbAlignment(uint32_t codecFourcc, uint32_t bitDepth) {
    return coherentDpbAlignment(codecFourcc, bitDepth);
}

inline uint64_t gpuVmEmbeddedBytes(uint32_t codecFourcc) {
    return coherentEmbeddedBytesForCodec(codecFourcc);
}

// Client high-water bytes for one stream in dynamic mode: session + hardware context + embedded
// + bitstream floor + IB + (refs + 1) DPB surfaces + one live target + alignment margin.
inline uint64_t gpuVmStreamBytes(uint32_t codecFourcc, uint32_t width, uint32_t height,
                                 uint32_t bitDepth, uint32_t refs,
                                 uint32_t ringDwords = kCoherentArenaRingDwords) {
    if (codecFourcc != PHXN_VCN_CODEC_AVC1 && codecFourcc != PHXN_VCN_CODEC_HVC1 &&
        codecFourcc != PHXN_VCN_CODEC_VP9 && codecFourcc != PHXN_VCN_CODEC_AV1)
        return 0;
    if (width == 0 || height == 0 || width > PHXN_VCN_MAX_DIM || height > PHXN_VCN_MAX_DIM ||
        (bitDepth != 8 && bitDepth != 10) || (bitDepth == 10 && codecFourcc == PHXN_VCN_CODEC_AVC1))
        return 0;
    if (refs == 0 || refs > kGpuVmMaxRefs)
        return 0;
    const uint32_t align = gpuVmDpbAlignment(codecFourcc, bitDepth);
    const uint64_t surface = gpuVmSurfaceBytes(width, height, bitDepth, align);
    const uint64_t hwCtx = gpuVmHwContextBytes(codecFourcc, width, height, bitDepth, refs);
    if (surface == 0 || hwCtx == 0)
        return 0;
    if (surface > kGpuVmMaxBoBytes || kCoherentSessionContextBytes + hwCtx > kGpuVmMaxBoBytes)
        return 0;
    return coherentClientArenaBytes(codecFourcc, width, height, bitDepth, refs, ringDwords);
}

// The effective byte bound for one stream: the connection cap, tightened by the live pool budget
// when one is reported. 0 poolBytes means "unknown" (plan against the quota, as with coherent).
inline uint64_t gpuVmEffectivePool(uint64_t poolBytes, uint64_t connCap = kGpuVmConnCap) {
    uint64_t cap = connCap == 0 ? kGpuVmConnCap : (connCap > kGpuVmConnCap ? kGpuVmConnCap : connCap);
    if (poolBytes == 0 || poolBytes > cap)
        return cap;
    return poolBytes;
}

inline bool gpuVmStreamFitsPool(uint64_t bytes, uint64_t poolBytes = 0,
                                uint64_t connCap = kGpuVmConnCap,
                                uint64_t ctxCap = kGpuVmCtxCap) {
    if (bytes == 0)
        return false;
    const uint64_t ccap =
        connCap == 0 ? kGpuVmConnCap : (connCap > kGpuVmConnCap ? kGpuVmConnCap : connCap);
    const uint64_t xcap = ctxCap == 0 ? kGpuVmCtxCap : (ctxCap > kGpuVmCtxCap ? kGpuVmCtxCap : ctxCap);
    if (bytes > xcap || bytes > ccap)
        return false;
    return bytes <= gpuVmEffectivePool(poolBytes, ccap);
}

// Exact DPB slot count to send in VCN_CTX CREATE: the SPS-derived reference count, with no
// coherent-arena slot inflation. Returns 0 when the stream does not fit the dynamic bounds.
inline uint32_t gpuVmDpbSlotsForStream(uint32_t codecFourcc, uint32_t width, uint32_t height,
                                       uint32_t bitDepth, uint32_t refs,
                                       uint64_t poolBytes = 0,
                                       uint32_t ringDwords = kCoherentArenaRingDwords,
                                       uint64_t connCap = kGpuVmConnCap) {
    const uint32_t slots = refs;
    if (slots == 0 || slots > PHXN_VCN_MAX_DPB)
        return 0;
    const uint64_t bytes = gpuVmStreamBytes(codecFourcc, width, height, bitDepth, slots, ringDwords);
    if (!gpuVmStreamFitsPool(bytes, poolBytes, connCap))
        return 0;
    return slots;
}

// How many equal-sized streams of this high-water size fit one connection's quotas (capped by the
// per-connection context limit). 0 when even one does not fit.
inline uint32_t gpuVmStreamsForConnection(uint64_t perStreamBytes, uint64_t poolBytes = 0,
                                          uint64_t connCap = kGpuVmConnCap,
                                          uint64_t ctxCap = kGpuVmCtxCap) {
    if (!gpuVmStreamFitsPool(perStreamBytes, poolBytes, connCap, ctxCap))
        return 0;
    const uint64_t limit = gpuVmEffectivePool(poolBytes, connCap);
    uint64_t count = limit / perStreamBytes;
    if (count > PHXN_VCN_MAX_CTX)
        count = PHXN_VCN_MAX_CTX;
    return static_cast<uint32_t>(count);
}

} // namespace phx_vcn
