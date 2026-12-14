//
//  test_phx_vcn_enc_session.cpp — offline unit tests for VCN 4.0.2 hardware encode ABI,
//  parameter-set generation (cross-checked with H264Parser / HevcParser), BGRA->NV12 conversion,
//  Annex-B -> AVCC/HVCC conversion, and EncodeSession IB packet verification under ASan/UBSan.
//
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <memory>
#include <vector>

#include "amd/phx_vcn_enc_msg.h"
#include "vcn/phx_h264_parser.h"
#include "vcn/phx_hevc_parser.h"
#include "vcn/phx_vcn_enc_session.h"

namespace {

using namespace phx_vcn;
using namespace phx_vcn_enc;

struct ParsedPackage {
    uint32_t sizeBytes = 0;
    uint32_t cmd = 0;
    std::vector<uint32_t> payload;
};

struct SubmittedIb {
    std::vector<uint32_t> raw;
    uint32_t engineType = 0;
    uint32_t sqSizeBytes = 0;
    uint32_t taskTotalBytes = 0;
    uint32_t taskId = 0;
    uint32_t taskHasFeedback = 0;
    std::vector<ParsedPackage> pkgs;
};

// Strict VCN 4.0 mock transport that validates every SQ header, package size, task_info sum,
// buffer VA bounds, and synthesizes valid feedback + Annex-B bitstream on OP_ENCODE.
class MockEncodeTransport final : public Transport {
public:
    struct Alloc {
        uint64_t va = 0;
        std::vector<uint8_t> mem;
        bool live = true;
    };

    bool failNextSubmit = false;
    bool injectZeroFeedback = false;
    uint32_t syntheticPadBytes = 8u;
    std::vector<SubmittedIb> submissions;
    std::vector<std::unique_ptr<Alloc>> allocs;
    uint64_t nextVa = 0x800C600000ull;
    uint32_t nextSeq = 1u;
    uint64_t clockMs = 100u;

    Buffer allocate(uint64_t size, uint32_t alignment) override {
        const uint64_t align = alignment ? alignment : 4096u;
        nextVa = (nextVa + align - 1ull) & ~(align - 1ull);
        auto a = std::make_unique<Alloc>();
        a->va = nextVa;
        a->mem.assign(static_cast<size_t>(size), 0u);
        nextVa += size;

        Buffer b{};
        b.va = a->va;
        b.cpu = a->mem.data();
        b.size = size;
        b.handle = static_cast<uint32_t>(allocs.size() + 1u);
        allocs.push_back(std::move(a));
        return b;
    }

    void release(const Buffer &b) override {
        assert(b.handle >= 1u && b.handle <= allocs.size());
        auto &a = allocs[b.handle - 1u];
        assert(a->live);
        a->live = false;
    }

    void flushCpuWrites(const Buffer &b, uint64_t off, uint64_t len) override {
        assert(off <= b.size && len <= b.size - off);
    }

    int readback(const Buffer &b, uint64_t off, uint64_t len) override {
        assert(off <= b.size && len <= b.size - off);
        return 0;
    }

    Alloc *findAlloc(uint64_t va, uint64_t len) {
        for (auto &a : allocs) {
            if (!a->live)
                continue;
            if (va >= a->va && va - a->va <= a->mem.size() &&
                len <= a->mem.size() - (va - a->va))
                return a.get();
        }
        return nullptr;
    }

    int submit(const uint32_t *ib, uint32_t dwords, uint32_t &seqOut) override {
        if (failNextSubmit) {
            failNextSubmit = false;
            return -EIO;
        }
        assert(ib != nullptr && dwords >= 4u);
        // Validate SQ header
        assert(ib[0] == kEngineInfoSize);
        assert(ib[1] == kEngineInfo);
        assert(ib[2] == kEngineTypeEncode);
        assert(ib[3] == dwords * 4u);

        SubmittedIb rec;
        rec.raw.assign(ib, ib + dwords);
        rec.engineType = ib[2];
        rec.sqSizeBytes = ib[3];

        uint32_t pos = 4u;
        bool inTask = false;
        uint32_t sumTaskBytes = 0;
        uint64_t bsVa = 0;
        uint32_t bsSize = 0;
        uint64_t fbVa = 0;
        bool isEncode = false;
        bool isHevc = false;
        uint32_t picType = kPicTypeI;

        while (pos < dwords) {
            const uint32_t pkgBytes = ib[pos];
            assert(pkgBytes >= 8u && (pkgBytes & 3u) == 0u);
            const uint32_t pkgDw = pkgBytes / 4u;
            assert(pos + pkgDw <= dwords);

            ParsedPackage pkg;
            pkg.sizeBytes = pkgBytes;
            pkg.cmd = ib[pos + 1u];
            for (uint32_t k = 2u; k < pkgDw; ++k)
                pkg.payload.push_back(ib[pos + k]);

            if (pkg.cmd == kCmdTaskInfo) {
                assert(pkgBytes == 20u);
                inTask = true;
                rec.taskTotalBytes = pkg.payload[0];
                rec.taskId = pkg.payload[1];
                rec.taskHasFeedback = pkg.payload[2];
            }
            if (inTask)
                sumTaskBytes += pkgBytes;

            if (pkg.cmd == kCmdSessionInfo) {
                assert(pkgBytes == 24u);
                assert(pkg.payload[0] == kVcn4InterfaceVersion);
                const uint64_t ctxVa = (static_cast<uint64_t>(pkg.payload[1]) << 32) | pkg.payload[2];
                assert(findAlloc(ctxVa, kSessionContextSize) != nullptr);
                assert(pkg.payload[3] == 0u);
            } else if (pkg.cmd == kCmdSessionInit) {
                assert(pkgBytes == 52u);  // 2 header + 11 VCN4 dwords
                isHevc = (pkg.payload[0] == kStandardHevc);
            } else if (pkg.cmd == kCmdRcPerPicEx) {
                assert(pkgBytes == 72u);  // 2 header + 16 VCN4 dwords
            } else if (pkg.cmd == kCmdSliceHeader) {
                assert(pkgBytes == (2u + kSliceHeaderMaxDwords + kSliceHeaderMaxInstructions * 2u) * 4u);
            } else if (pkg.cmd == kCmdEncParams) {
                assert(pkgBytes == 52u);  // 2 header + 11 dwords
                picType = pkg.payload[0];
            } else if (pkg.cmd == kCmdH264EncParams) {
                assert(pkgBytes == 80u);  // 2 header + 18 VCN4 dwords
            } else if (pkg.cmd == kCmdCtx) {
                // 2 + 6 + 34*4 + 2 + 34*4 + 5 = 287 dwords = 1148 bytes
                assert(pkgBytes == 1148u);
            } else if (pkg.cmd == kCmdBitstream) {
                assert(pkgBytes == 28u);
                bsVa = (static_cast<uint64_t>(pkg.payload[1]) << 32) | pkg.payload[2];
                bsSize = pkg.payload[3];
                assert(findAlloc(bsVa, bsSize) != nullptr);
            } else if (pkg.cmd == kCmdFeedback) {
                assert(pkgBytes == 28u);
                fbVa = (static_cast<uint64_t>(pkg.payload[1]) << 32) | pkg.payload[2];
                assert(pkg.payload[4] == kFeedbackPartitionBytes);
                assert(findAlloc(fbVa, kFeedbackPartitionBytes) != nullptr);
            } else if (pkg.cmd == kCmdOutputFormat) {
                assert(pkgBytes == 24u);  // VCN4: 2 header + 4 payload dwords
            } else if (pkg.cmd == kOpEncode) {
                isEncode = true;
            }

            rec.pkgs.push_back(std::move(pkg));
            pos += pkgDw;
        }
        assert(inTask && rec.taskTotalBytes == sumTaskBytes);

        if (isEncode) {
            Alloc *bs = findAlloc(bsVa, bsSize);
            Alloc *fb = findAlloc(fbVa, kFeedbackPartitionBytes);
            assert(bs != nullptr && fb != nullptr);

            // Synthesize Annex-B VCL slice payload.
            std::vector<uint8_t> slice;
            slice.push_back(0x00u);
            slice.push_back(0x00u);
            slice.push_back(0x00u);
            slice.push_back(0x01u);
            if (isHevc) {
                const uint8_t nalType = (picType == kPicTypeI) ? 19u : 1u;
                slice.push_back(static_cast<uint8_t>(nalType << 1));
                slice.push_back(0x01u);
            } else {
                slice.push_back(picType == kPicTypeI ? 0x65u : 0x41u);
            }
            for (uint32_t i = 0; i < 64u; ++i)
                slice.push_back(static_cast<uint8_t>(0xA0u + (i & 0x1Fu)));

            memcpy(bs->mem.data() + (bsVa - bs->va), slice.data(), slice.size());

            uint32_t fbWords[kFeedbackPartitionDwords] = {};
            fbWords[kFeedbackStatusIdx] = 1u;
            fbWords[kFeedbackBsOffsetIdx] = 0u;
            if (injectZeroFeedback) {
                fbWords[kFeedbackBsSizeIdx] = 0u;
                fbWords[kFeedbackBsPadIdx] = 0u;
            } else {
                fbWords[kFeedbackBsSizeIdx] = static_cast<uint32_t>(slice.size()) + syntheticPadBytes;
                fbWords[kFeedbackBsPadIdx] = syntheticPadBytes;
            }
            memcpy(fb->mem.data() + (fbVa - fb->va), fbWords, sizeof(fbWords));
        }

        submissions.push_back(std::move(rec));
        seqOut = nextSeq++;
        return 0;
    }

    int isComplete(uint32_t seq) override {
        (void)seq;
        return 1;
    }

    uint64_t nowMs() override { return clockMs; }
    void sleepMs(uint32_t ms) override { clockMs += ms; }

    size_t liveAllocs() const {
        size_t n = 0;
        for (const auto &a : allocs)
            if (a->live)
                n++;
        return n;
    }
};

void testMemoryPlan() {
    EncodeConfig cfg{};
    EncodeMemoryPlan plan{};

    // Invalid geometries fail closed
    cfg.width = 0; cfg.height = 1080;
    assert(!planEncodeMemory(cfg, plan));
    cfg.width = 1921; cfg.height = 1080;  // odd width
    assert(!planEncodeMemory(cfg, plan));
    cfg.width = 8192; cfg.height = 4320;  // exceeds 4K
    assert(!planEncodeMemory(cfg, plan));

    // 1080p H.264 fits easily inside 58 MiB coherent arena
    cfg.codec = Codec::H264;
    cfg.width = 1920;
    cfg.height = 1080;
    assert(planEncodeMemory(cfg, plan));
    assert(plan.alignedWidth == 1920 && plan.alignedHeight == 1088);
    assert(plan.totalBytes < (58ull << 20));
    assert(plan.collocBytes > 0);

    // 4K HEVC also fits inside 58 MiB coherent arena
    cfg.codec = Codec::Hevc;
    cfg.width = 3840;
    cfg.height = 2160;
    assert(planEncodeMemory(cfg, plan));
    assert(plan.alignedWidth == 3840 && plan.alignedHeight == 2160);
    assert(plan.collocBytes == 0);
    assert(plan.totalBytes < (58ull << 20));
}

void testParameterSetsWithExistingParsers() {
    ParamSetConfig cfg{};
    cfg.width = 1920;
    cfg.height = 1080;
    cfg.fpsNum = 60;
    cfg.fpsDen = 1;
    cfg.h264ProfileIdc = 100u;
    cfg.cabac = true;

    // H.264 SPS + PPS cross-checked with phx_vcn::H264Parser
    const auto sps = buildH264Sps(cfg);
    const auto pps = buildH264Pps(cfg);
    assert(!sps.empty() && (sps[0] & 0x1Fu) == 7u);
    assert(!pps.empty() && (pps[0] & 0x1Fu) == 8u);

    H264Parser h264;
    assert(h264.parseNal(sps.data(), sps.size()).ok);
    assert(h264.parseNal(pps.data(), pps.size()).ok);
    const H264Sps &parsedSps = h264.sps(0);
    const H264Pps &parsedPps = h264.pps(0);
    assert(parsedSps.valid && parsedPps.valid);
    assert(parsedSps.profileIdc == 100u);
    assert(parsedSps.codedWidth() == 1920u && parsedSps.codedHeight() == 1088u);
    assert(parsedSps.maxNumRefFrames == 1u);
    assert(parsedPps.entropyCodingModeFlag == true);
    assert(parsedPps.deblockingFilterControlPresentFlag == true);

    // HEVC VPS + SPS + PPS cross-checked with phx_vcn::HevcParser
    const auto vps = buildHevcVps(cfg);
    const auto hsps = buildHevcSps(cfg);
    const auto hpps = buildHevcPps();
    assert(vps.size() > 2 && ((vps[0] >> 1) & 0x3Fu) == 32u);
    assert(hsps.size() > 2 && ((hsps[0] >> 1) & 0x3Fu) == 33u);
    assert(hpps.size() > 2 && ((hpps[0] >> 1) & 0x3Fu) == 34u);

    HevcParser hevc;
    assert(hevc.parseNal(vps.data(), vps.size()).ok);
    assert(hevc.parseNal(hsps.data(), hsps.size()).ok);
    assert(hevc.parseNal(hpps.data(), hpps.size()).ok);
    const HevcSps &pHevcSps = hevc.sps(0);
    const HevcPps &pHevcPps = hevc.pps(0);
    assert(pHevcSps.valid && pHevcPps.valid);
    assert(pHevcSps.picWidthInLumaSamples == 1920u);
    assert(pHevcSps.picHeightInLumaSamples == 1088u);
    assert(pHevcSps.sampleAdaptiveOffsetEnabledFlag == false);
    assert(pHevcSps.ampEnabledFlag == false);
    assert(pHevcPps.cuQpDeltaEnabledFlag == true);
}

void testAnnexBAndBgraConversion() {
    // Multi-NALU with SPS + PPS + IDR (mixed 4-byte and 3-byte start codes)
    const uint8_t annexB[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x29,  // SPS (dropped)
        0x00, 0x00, 0x01,       0x68, 0xEE, 0x3C,        // PPS (dropped)
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21,  // IDR (kept: 4 bytes)
    };
    const auto lp = annexBToLengthPrefixed(annexB, sizeof(annexB), false, true);
    assert(lp.size() == 8u);
    assert(lp[0] == 0 && lp[1] == 0 && lp[2] == 0 && lp[3] == 4);
    assert(lp[4] == 0x65 && lp[5] == 0x88 && lp[6] == 0x84 && lp[7] == 0x21);

    // Bare NALU fallback
    const uint8_t bare[] = {0x41, 0x9A, 0x01};
    const auto lpBare = annexBToLengthPrefixed(bare, sizeof(bare), false, true);
    assert(lpBare.size() == 7u && lpBare[3] == 3u && lpBare[4] == 0x41);

    // BGRA -> NV12 conversion (pure white in video range -> Y ~= 235, U/V ~= 128)
    const uint32_t w = 32, h = 18, aw = 32, ah = 32;
    std::vector<uint8_t> bgra(w * h * 4, 255u);
    std::vector<uint8_t> y(aw * ah, 0u);
    std::vector<uint8_t> uv(aw * (ah / 2), 0u);
    convertBgraToNv12(bgra.data(), w * 4, w, h, aw, ah, false, y.data(), aw, uv.data(), aw);
    assert(y[0] >= 233 && y[0] <= 237);
    assert(y[(ah - 1) * aw + (aw - 1)] == y[0]);  // edge-replicated bottom padding
    assert(uv[0] >= 126 && uv[0] <= 130);
    assert(uv[1] >= 126 && uv[1] <= 130);
}

void testEncodeSessionFlow(Codec codec) {
    MockEncodeTransport transport;
    EncodeSession session;

    EncodeConfig cfg{};
    cfg.codec = codec;
    cfg.width = 1280;
    cfg.height = 720;
    cfg.fpsNum = 60;
    cfg.fpsDen = 1;
    cfg.bitrateBps = 5000000;
    cfg.maxBitrateBps = 7500000;
    cfg.rateControl = RateControlMode::Vbr;
    cfg.gopLength = 3;  // frames 0, 3 are IDR; 1, 2, 4 are P
    cfg.lowLatency = true;

    assert(session.open(transport, cfg) == 0);
    assert(session.isOpen());
    assert(transport.submissions.size() == 1u);  // init + RC + preset IB
    assert(transport.liveAllocs() == 5u);

    std::vector<uint8_t> yPlane(cfg.width * cfg.height, 128u);
    std::vector<uint8_t> uvPlane(cfg.width * (cfg.height / 2), 128u);
    std::vector<uint8_t> bgraPlane(cfg.width * cfg.height * 4, 200u);

    for (uint32_t i = 0; i < 6u; ++i) {
        EncodeFrameInput in{};
        if ((i & 1u) == 0) {
            in.format = EncodePixelFormat::Nv12;
            in.plane0 = yPlane.data();
            in.stride0 = cfg.width;
            in.plane1 = uvPlane.data();
            in.stride1 = cfg.width;
        } else {
            in.format = EncodePixelFormat::Bgra32;
            in.plane0 = bgraPlane.data();
            in.stride0 = cfg.width * 4u;
        }
        in.forceKeyFrame = (i == 5u);  // forced IDR mid-GOP

        EncodeFrameOutput out{};
        assert(session.encodeFrame(in, out) == 0);
        const bool expectIdr = (i == 0 || i == 3 || i == 5);
        assert(out.isIdr == expectIdr);
        assert(out.frameIndex == i);
        assert(out.feedbackStatus == 1u);
        assert(out.annexB.size() > 64u);

        // Verify DPB ping-pong indices in the submitted ENC_PARAMS package.
        const auto &sub = transport.submissions.back();
        bool foundEncParams = false;
        for (const auto &pkg : sub.pkgs) {
            if (pkg.cmd == kCmdEncParams) {
                foundEncParams = true;
                const uint32_t refIdx = pkg.payload[9];
                const uint32_t recIdx = pkg.payload[10];
                if (expectIdr) {
                    assert(pkg.payload[0] == kPicTypeI);
                    assert(refIdx == 0xFFFFFFFFu);
                    assert(recIdx == 0u);
                } else {
                    assert(pkg.payload[0] == kPicTypeP);
                    assert(refIdx < 2u && recIdx < 2u && refIdx != recIdx);
                }
            }
        }
        assert(foundEncParams);

        if (i == 2u) {
            // Dynamic CBR rate-control reconfiguration mid-stream
            assert(session.reconfigureRateControl(3000000u, 3000000u, RateControlMode::Cbr) == 0);
        }
    }

    assert(session.framesEncoded() == 6u);
    session.close();
    assert(!session.isOpen());
    assert(transport.liveAllocs() == 0u);  // zero buffer leaks

    // Verify last IB emitted OP_CLOSE_SESSION
    const auto &closeIb = transport.submissions.back();
    bool sawClose = false;
    for (const auto &pkg : closeIb.pkgs)
        if (pkg.cmd == kOpCloseSession)
            sawClose = true;
    assert(sawClose);
}

void testFaultPaths() {
    MockEncodeTransport transport;
    EncodeSession session;
    EncodeConfig cfg{};
    cfg.codec = Codec::H264;
    cfg.width = 640;
    cfg.height = 480;

    transport.failNextSubmit = true;
    assert(session.open(transport, cfg) == -EIO);
    assert(!session.isOpen());
    assert(transport.liveAllocs() == 0u);

    assert(session.open(transport, cfg) == 0);
    transport.injectZeroFeedback = true;
    std::vector<uint8_t> y(cfg.width * cfg.height, 64u);
    std::vector<uint8_t> uv(cfg.width * (cfg.height / 2), 128u);
    EncodeFrameInput in{EncodePixelFormat::Nv12, y.data(), cfg.width, uv.data(), cfg.width, false};
    EncodeFrameOutput out{};
    assert(session.encodeFrame(in, out) == -EIO);
    session.close();
    assert(transport.liveAllocs() == 0u);
}

}  // namespace

int main() {
    testMemoryPlan();
    testParameterSetsWithExistingParsers();
    testAnnexBAndBgraConversion();
    testEncodeSessionFlow(Codec::H264);
    testEncodeSessionFlow(Codec::Hevc);
    testFaultPaths();
    printf("test_phx_vcn_enc_session: OK (H.264 + HEVC + parser cross-check + DPB ping-pong + RC reconfig + faults)\n");
    return 0;
}
