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
    int pollReturn = 1;
    int waitBoundedReturn = 1;
    uint32_t waitBoundedCalls = 0;
    bool holdCompletion = false;
    bool directUploadSupported = false;
    DirectUploadSource *directUpload = nullptr;
    uint32_t closeSawPending = 0;
    uint8_t allocFill = 0u;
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
        a->mem.assign(static_cast<size_t>(size), allocFill);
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
        if (directUpload && off == 0 && directUpload->lumaBytes + directUpload->chromaBytes <= len) {
            directUpload->consumed = true;
            directUpload = nullptr;
        }
    }
    void armDirectUpload(DirectUploadSource *source) override { directUpload = source; }
    void clearDirectUpload() override { directUpload = nullptr; }
    bool supportsDirectUpload() const override { return directUploadSupported; }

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
            } else if (pkg.cmd == kOpCloseSession) {
                closeSawPending = static_cast<uint32_t>(std::count_if(
                    submissions.begin(), submissions.end(), [](const SubmittedIb &prior) {
                        return std::any_of(prior.pkgs.begin(), prior.pkgs.end(),
                                           [](const ParsedPackage &entry) {
                                               return entry.cmd == kOpEncode;
                                           });
                    }));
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
        return holdCompletion ? 0 : pollReturn;
    }

    int waitBounded(uint32_t seq, uint32_t timeoutMs) override {
        (void)seq;
        (void)timeoutMs;
        waitBoundedCalls++;
        return waitBoundedReturn;
    }

    uint64_t nowMs() override { return clockMs; }
    void sleepMs(uint32_t ms) override { clockMs += ms; }
    std::vector<uint32_t> pollAttempts;
    void pollYield(uint32_t attempt) override {
        pollAttempts.push_back(attempt);
        sleepMs(1u);
    }

    size_t liveAllocs() const {
        size_t n = 0;
        for (const auto &a : allocs)
            if (a->live)
                n++;
        return n;
    }
};

void testAsyncDoubleBuffering() {
    MockEncodeTransport transport;
    EncodeSession session;
    EncodeConfig cfg{};
    cfg.codec = Codec::Hevc;
    cfg.width = 256;
    cfg.height = 256;
    cfg.pipelineDepth = 2;
    cfg.gopLength = 8;
    assert(session.open(transport, cfg) == 0);
    assert(session.pipelineDepth() == 2u);
    std::vector<uint8_t> y(cfg.width * cfg.height, 0x41u);
    std::vector<uint8_t> uv(cfg.width * (cfg.height / 2u), 0x82u);
    EncodeFrameInput in{EncodePixelFormat::Nv12, y.data(), cfg.width, uv.data(), cfg.width, false};
    transport.holdCompletion = true;
    uint32_t slot0 = 9u, slot1 = 9u;
    assert(session.submitFrame(in, slot0) == 0);
    assert(session.submitFrame(in, slot1) == 0);
    assert(slot0 != slot1 && session.pendingFrames() == 2u);
    assert(session.reconfigureRateControl(3000000u, 4000000u, RateControlMode::Vbr) == -EBUSY);
    uint32_t slot2 = 9u;
    assert(session.submitFrame(in, slot2) == -EAGAIN);
    const SubmittedIb &ib0 = transport.submissions[1];
    const SubmittedIb &ib1 = transport.submissions[2];
    uint64_t luma[2] = {}, bitstream[2] = {}, feedback[2] = {};
    uint32_t rec[2] = {};
    const SubmittedIb *ibs[] = {&ib0, &ib1};
    for (uint32_t i = 0; i < 2; ++i) {
        for (const auto &pkg : ibs[i]->pkgs) {
            if (pkg.cmd == kCmdEncParams) {
                luma[i] = (static_cast<uint64_t>(pkg.payload[2]) << 32) | pkg.payload[3];
                rec[i] = pkg.payload[10];
            } else if (pkg.cmd == kCmdBitstream) {
                bitstream[i] = (static_cast<uint64_t>(pkg.payload[1]) << 32) | pkg.payload[2];
            } else if (pkg.cmd == kCmdFeedback) {
                feedback[i] = (static_cast<uint64_t>(pkg.payload[1]) << 32) | pkg.payload[2];
            }
        }
    }
    assert(luma[0] != luma[1] && bitstream[0] != bitstream[1] && feedback[0] != feedback[1]);
    assert(rec[0] == 0u && rec[1] == 1u);
    transport.holdCompletion = false;
    EncodeFrameOutput out{};
    assert(session.collectFrame(slot0, out) == 0 && out.frameIndex == 0u && out.annexB.size() > 64u);
    assert(session.pendingFrames() == 1u);
    assert(session.collectFrame(slot1, out) == 0 && out.frameIndex == 1u && out.poc == 1u);
    assert(session.pendingFrames() == 0u);
    transport.holdCompletion = true;
    uint32_t closeSlot = 0;
    assert(session.submitFrame(in, closeSlot) == 0);
    transport.holdCompletion = false;
    const size_t beforeClose = transport.submissions.size();
    session.close();
    assert(transport.submissions.size() == beforeClose + 1u);
    assert(transport.closeSawPending == 3u);
    assert(transport.liveAllocs() == 0u);
    const auto &closeIb = transport.submissions.back();
    bool hasClose = false;
    for (const auto &pkg : closeIb.pkgs)
        hasClose |= pkg.cmd == kOpCloseSession;
    assert(hasClose);
}

void testDirectUploadAndFallback() {
    MockEncodeTransport transport;
    transport.directUploadSupported = true;
    EncodeSession session;
    EncodeConfig cfg{};
    cfg.codec = Codec::Hevc;
    cfg.width = 256;
    cfg.height = 256;
    assert(session.open(transport, cfg) == 0);
    const EncodeMemoryPlan &plan = session.memoryPlan();
    std::vector<uint8_t> contiguous(plan.inputLumaSize + plan.inputChromaSize, 0x5Au);
    EncodeFrameInput direct{EncodePixelFormat::Nv12, contiguous.data(), plan.inputRowBytes,
                            contiguous.data() + plan.inputLumaSize, plan.inputRowBytes, false};
    direct.plane0Bytes = plan.inputLumaSize;
    direct.plane1Bytes = plan.inputChromaSize;
    transport.allocs[2]->mem.assign(plan.inputLumaSize + plan.inputChromaSize, 0xA5u);
    EncodeFrameOutput out{};
    assert(session.encodeFrame(direct, out) == 0 && out.directUploadUsed);
    assert(std::all_of(transport.allocs[2]->mem.begin(), transport.allocs[2]->mem.end(),
                       [](uint8_t b) { return b == 0xA5u; }));
    session.close();

    MockEncodeTransport p010Transport;
    p010Transport.directUploadSupported = true;
    EncodeSession p010Session;
    cfg.bitDepth = 10u;
    assert(p010Session.open(p010Transport, cfg) == 0);
    const EncodeMemoryPlan &p010Plan = p010Session.memoryPlan();
    std::vector<uint8_t> p010Luma(p010Plan.inputLumaSize, 0x61u);
    std::vector<uint8_t> p010Chroma(p010Plan.inputChromaSize, 0x72u);
    EncodeFrameInput p010{EncodePixelFormat::P010, p010Luma.data(), p010Plan.inputRowBytes,
                          p010Chroma.data(), p010Plan.inputRowBytes, false};
    p010.plane0Bytes = p010Plan.inputLumaSize;
    p010.plane1Bytes = p010Plan.inputChromaSize;
    assert(p010Session.encodeFrame(p010, out) == 0 && out.directUploadUsed);
    assert(std::all_of(p010Transport.allocs[2]->mem.begin(), p010Transport.allocs[2]->mem.end(),
                       [](uint8_t b) { return b == 0u; }));
    p010Session.close();

    MockEncodeTransport fallbackTransport;
    fallbackTransport.directUploadSupported = true;
    EncodeSession fallback;
    cfg.bitDepth = 8u;
    cfg.width = 1920;
    cfg.height = 1080;
    assert(fallback.open(fallbackTransport, cfg) == 0);
    std::vector<uint8_t> y(cfg.width * cfg.height, 0x19u);
    std::vector<uint8_t> uv(cfg.width * (cfg.height / 2u), 0x37u);
    EncodeFrameInput unaligned{EncodePixelFormat::Nv12, y.data(), cfg.width, uv.data(), cfg.width, false};
    assert(fallback.encodeFrame(unaligned, out) == 0 && !out.directUploadUsed);
    const auto &input = fallbackTransport.allocs[2]->mem;
    const auto &fallbackPlan = fallback.memoryPlan();
    assert(input[(cfg.height - 1u) * fallbackPlan.inputRowBytes] == 0x19u);
    assert(input[(cfg.height) * fallbackPlan.inputRowBytes] == 0x19u);
    fallback.close();

    MockEncodeTransport mismatchTransport;
    mismatchTransport.directUploadSupported = true;
    EncodeSession mismatch;
    cfg.bitDepth = 8u;
    cfg.width = 256u;
    cfg.height = 256u;
    assert(mismatch.open(mismatchTransport, cfg) == 0);
    std::vector<uint8_t> strideY(257u * cfg.height, 0x44u);
    std::vector<uint8_t> strideUv(257u * cfg.height / 2u, 0x66u);
    EncodeFrameInput mismatched{EncodePixelFormat::Nv12, strideY.data(), 257u,
                                strideUv.data(), 257u, false};
    assert(mismatch.encodeFrame(mismatched, out) == 0 && !out.directUploadUsed);
    mismatch.close();
}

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

    // 10-bit is HEVC Main10 only (H.264 10-bit and other depths fail closed).
    cfg.bitDepth = 10;
    cfg.codec = Codec::H264;
    assert(!planEncodeMemory(cfg, plan));
    cfg.bitDepth = 12;
    cfg.codec = Codec::Hevc;
    assert(!planEncodeMemory(cfg, plan));

    // 1080p HEVC Main10 P010 doubles input/DPB plane sizes (radv dpb_image_sizes x2).
    cfg.bitDepth = 10;
    cfg.codec = Codec::Hevc;
    cfg.width = 1920;
    cfg.height = 1080;
    assert(planEncodeMemory(cfg, plan));
    assert(plan.alignedWidth == 1920 && plan.alignedHeight == 1088);
    assert(plan.inputPitch == 2048u);       // element/sample pitch
    assert(plan.inputRowBytes == 4096u);    // P010: 2 bytes per sample
    assert(plan.inputLumaSize == 4456448u); // 4096 * 1088
    assert(plan.inputChromaSize == 2228224u);  // 4096 * 544
    assert(plan.dpbPitch == 2048u);
    assert(plan.dpbLumaSize == 4456448u);   // 2048 * 1088 * 2
    assert(plan.dpbChromaSize == 2228224u); // (2048 * 1088 / 2) * 2
    assert(plan.dpbTotalBytes == 2ull * (plan.dpbLumaSize + plan.dpbChromaSize));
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
    assert(pHevcSps.generalProfileIdc == 1u);  // Main
    assert(pHevcSps.bitDepthLumaMinus8 == 0u && pHevcSps.bitDepthChromaMinus8 == 0u);
    assert(pHevcSps.maxBitDepth() == 8u);
    assert(pHevcSps.maxTransformHierarchyDepthInter == 4u);
    assert(pHevcSps.maxTransformHierarchyDepthIntra == 4u);
    assert(pHevcSps.picWidthInLumaSamples == 1920u);
    assert(pHevcSps.picHeightInLumaSamples == 1088u);
    assert(pHevcSps.sampleAdaptiveOffsetEnabledFlag == false);
    assert(pHevcSps.ampEnabledFlag == false);
    assert(pHevcPps.cuQpDeltaEnabledFlag == true);

    // HEVC Main10 VPS/SPS/PPS: profile_idc=2, bit_depth_luma/chroma_minus8=2.
    cfg.bitDepth = 10;
    const auto vps10 = buildHevcVps(cfg);
    const auto sps10 = buildHevcSps(cfg);
    const auto pps10 = buildHevcPps();
    HevcParser hevc10;
    assert(hevc10.parseNal(vps10.data(), vps10.size()).ok);
    assert(hevc10.parseNal(sps10.data(), sps10.size()).ok);
    assert(hevc10.parseNal(pps10.data(), pps10.size()).ok);
    const HevcVps &pVps10 = hevc10.vps(0);
    const HevcSps &pSps10 = hevc10.sps(0);
    const HevcPps &pPps10 = hevc10.pps(0);
    assert(pVps10.valid && pSps10.valid && pPps10.valid);
    assert(pVps10.generalProfileIdc == 2u);  // Main 10
    assert(pSps10.generalProfileIdc == 2u);
    assert(pSps10.bitDepthLumaMinus8 == 2u && pSps10.bitDepthChromaMinus8 == 2u);
    assert(pSps10.maxBitDepth() == 10u);
    assert(pSps10.maxTransformHierarchyDepthInter == 4u);
    assert(pSps10.maxTransformHierarchyDepthIntra == 4u);
    assert(pSps10.picWidthInLumaSamples == 1920u);
    assert(pSps10.picHeightInLumaSamples == 1088u);
    assert(pPps10.cuQpDeltaEnabledFlag == true);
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

        // 8-bit IPPP path must keep Mesa's 256B_D swizzle and 8-bit NV12/P010-off formats.
        bool foundCtx = false, foundInputFmt = false, foundOutputFmt = false;
        for (const auto &pkg : sub.pkgs) {
            if (pkg.cmd == kCmdCtx) {
                foundCtx = true;
                assert(pkg.payload[2] == kRecSwizzle256BD);
            } else if (pkg.cmd == kCmdInputFormat) {
                foundInputFmt = true;
                assert(pkg.payload.size() == 7u);
                assert(pkg.payload[5] == kColorBitDepth8);
                assert(pkg.payload[6] == kColorPackingNv12);
            } else if (pkg.cmd == kCmdOutputFormat) {
                foundOutputFmt = true;
                assert(pkg.payload[3] == kColorBitDepth8);
            }
        }
        assert(foundCtx && foundInputFmt && foundOutputFmt);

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

void testHevcMain10P010Flow() {
    MockEncodeTransport transport;
    EncodeSession session;
    EncodeConfig cfg{};
    cfg.codec = Codec::Hevc;
    cfg.bitDepth = 10;
    cfg.width = 640;
    cfg.height = 360;
    cfg.fpsNum = 30;
    cfg.fpsDen = 1;
    cfg.gopLength = 2;

    assert(session.open(transport, cfg) == 0);
    assert(transport.liveAllocs() == 5u);
    const EncodeMemoryPlan &plan = session.memoryPlan();
    assert(plan.inputPitch == 768u);
    assert(plan.inputRowBytes == 1536u);
    assert(plan.inputLumaSize == 565248u);   // 1536 * 368
    assert(plan.inputChromaSize == 282624u); // 1536 * 184

    // Allocation order in open(): sessionCtx, dpb, input, bitstream, feedback.
    assert(transport.allocs.size() == 5u);
    auto &inputAlloc = transport.allocs[2];
    assert(inputAlloc->mem.size() == plan.inputLumaSize + plan.inputChromaSize);

    const uint32_t srcStrideY = cfg.width * 2u + 8u;  // extra row padding on source
    const uint32_t srcStrideUV = cfg.width * 2u + 4u;
    std::vector<uint8_t> yPlane(static_cast<size_t>(srcStrideY) * cfg.height, 0u);
    std::vector<uint8_t> uvPlane(static_cast<size_t>(srcStrideUV) * (cfg.height / 2u), 0u);
    for (uint32_t y = 0; y < cfg.height; ++y) {
        for (uint32_t x = 0; x < cfg.width; ++x) {
            const uint16_t v = static_cast<uint16_t>(64u + ((x + y * 3u) & 0x3FFu));
            yPlane[static_cast<size_t>(y) * srcStrideY + x * 2u + 0u] =
                static_cast<uint8_t>(v & 0xFFu);
            yPlane[static_cast<size_t>(y) * srcStrideY + x * 2u + 1u] =
                static_cast<uint8_t>(v >> 8);
        }
    }
    for (uint32_t cy = 0; cy < cfg.height / 2u; ++cy) {
        for (uint32_t cx = 0; cx < cfg.width; ++cx) {
            const uint16_t v = static_cast<uint16_t>(256u + ((cx + cy) & 0xFFu));
            uvPlane[static_cast<size_t>(cy) * srcStrideUV + cx * 2u + 0u] =
                static_cast<uint8_t>(v & 0xFFu);
            uvPlane[static_cast<size_t>(cy) * srcStrideUV + cx * 2u + 1u] =
                static_cast<uint8_t>(v >> 8);
        }
    }

    EncodeFrameInput in{};
    in.format = EncodePixelFormat::P010;
    in.plane0 = yPlane.data();
    in.stride0 = srcStrideY;
    in.plane1 = uvPlane.data();
    in.stride1 = srcStrideUV;
    EncodeFrameOutput out{};

    // Format/depth mismatches fail closed without submitting an encode.
    EncodeFrameInput bad{};
    bad.format = EncodePixelFormat::Nv12;
    bad.plane0 = yPlane.data();
    bad.stride0 = srcStrideY;
    bad.plane1 = uvPlane.data();
    bad.stride1 = srcStrideUV;
    assert(session.encodeFrame(bad, out) == -EINVAL);
    EncodeFrameInput badP1 = in;
    badP1.plane1 = nullptr;
    assert(session.encodeFrame(badP1, out) == -EINVAL);

    assert(session.encodeFrame(in, out) == 0);
    assert(out.isIdr && out.frameIndex == 0u && out.poc == 0u);
    assert(out.annexB.size() > 64u);

    // P010 copy verification: active rows, right edge replication, and bottom replication.
    const uint8_t *dstY = inputAlloc->mem.data();
    const uint8_t *dstUV = inputAlloc->mem.data() + plan.inputLumaSize;
    const uint32_t lumaRowBytes = cfg.width * 2u;
    for (uint32_t y = 0; y < cfg.height; ++y) {
        const uint8_t *srcRow = yPlane.data() + static_cast<size_t>(y) * srcStrideY;
        const uint8_t *dstRow = dstY + static_cast<size_t>(y) * plan.inputRowBytes;
        assert(memcmp(dstRow, srcRow, lumaRowBytes) == 0);
        for (uint32_t x = lumaRowBytes; x < plan.inputRowBytes; x += 2u) {
            assert(dstRow[x + 0u] == dstRow[lumaRowBytes - 2u]);
            assert(dstRow[x + 1u] == dstRow[lumaRowBytes - 1u]);
        }
    }
    for (uint32_t y = cfg.height; y < plan.alignedHeight; ++y) {
        assert(memcmp(dstY + static_cast<size_t>(y) * plan.inputRowBytes,
                      dstY + static_cast<size_t>(cfg.height - 1u) * plan.inputRowBytes,
                      plan.inputRowBytes) == 0);
    }
    for (uint32_t cy = 0; cy < cfg.height / 2u; ++cy) {
        const uint8_t *srcRow = uvPlane.data() + static_cast<size_t>(cy) * srcStrideUV;
        const uint8_t *dstRow = dstUV + static_cast<size_t>(cy) * plan.inputRowBytes;
        assert(memcmp(dstRow, srcRow, lumaRowBytes) == 0);
        for (uint32_t x = lumaRowBytes; x < plan.inputRowBytes; x += 4u) {
            assert(memcmp(dstRow + x, dstRow + lumaRowBytes - 4u, 4u) == 0);
        }
    }
    for (uint32_t cy = cfg.height / 2u; cy < plan.alignedHeight / 2u; ++cy) {
        assert(memcmp(dstUV + static_cast<size_t>(cy) * plan.inputRowBytes,
                      dstUV + static_cast<size_t>(cfg.height / 2u - 1u) * plan.inputRowBytes,
                      plan.inputRowBytes) == 0);
    }

    // Verify VCN 4.0 Main10 message fields in the submitted IB.
    const auto &sub = transport.submissions.back();
    bool sawInput = false, sawOutput = false, sawCtx = false, sawParams = false;
    for (const auto &pkg : sub.pkgs) {
        if (pkg.cmd == kCmdInputFormat) {
            sawInput = true;
            assert(pkg.payload.size() == 7u);
            assert(pkg.payload[0] == kColorVolumeBt709);
            assert(pkg.payload[1] == kColorSpaceYuv);
            assert(pkg.payload[2] == 0u);
            assert(pkg.payload[3] == kChromaSubsampling420);
            assert(pkg.payload[4] == kChromaLocationInterstitial);
            assert(pkg.payload[5] == kColorBitDepth10);
            assert(pkg.payload[6] == kColorPackingP010);
        } else if (pkg.cmd == kCmdOutputFormat) {
            sawOutput = true;
            assert(pkg.payload.size() == 4u);
            assert(pkg.payload[2] == kChromaLocationInterstitial);
            assert(pkg.payload[3] == kColorBitDepth10);
        } else if (pkg.cmd == kCmdCtx) {
            sawCtx = true;
            assert(pkg.payload.size() == 6u + kMaxReconstructedPictures * 4u + 2u +
                                           kMaxReconstructedPictures * 4u + 5u);
            assert(pkg.payload[2] == kRecSwizzle10BitVcn4);
            assert(pkg.payload[3] == plan.dpbPitch);
            assert(pkg.payload[4] == plan.dpbPitch);
            assert(pkg.payload[5] == plan.dpbSlots);
        } else if (pkg.cmd == kCmdEncParams) {
            sawParams = true;
            assert(pkg.payload.size() == 11u);
            assert(pkg.payload[6] == plan.inputPitch);
            assert(pkg.payload[7] * 4u == plan.inputRowBytes);  // P010 UV pair
            assert(pkg.payload[8] == kInputSwizzleLinear);
        }
    }
    assert(sawInput && sawOutput && sawCtx && sawParams);

    // Second frame is a P frame using the same P010 path.
    assert(session.encodeFrame(in, out) == 0);
    assert(!out.isIdr && out.frameIndex == 1u);
    assert(session.framesEncoded() == 2u);

    session.close();
    assert(!session.isOpen());
    assert(transport.liveAllocs() == 0u);
}

// ---- Offline reference-frame geometry / padding regression (no VCN hardware, no real stream) ----
// Synthetic self-made patterns exercise 1728x1080 and 1920x1080 UU geometries:
// frame 0 = 8 vertical colour bars; frame 1 = bars + moving 96x96 block; frame 2 = moved block +
// a localized central patch; frame 3 = frame 2 + one small bottom-left localized update.
// The exact NV12 surface handed to the VCN transport is compared frame-by-frame against an
// independent reference reader. This is a CPU simulation of the transport input boundary, not
// a decoded VCN bitstream and not real UU capture.
struct RefRgb {
    uint8_t r, g, b;
};

struct RefYuv {
    int y, u, v;
};

static const RefRgb kPatternPalette[12] = {
    {255, 255, 255}, {255, 255, 0},   {0, 255, 255},   {0, 255, 0},
    {255, 0, 255},   {255, 0, 0},     {0, 0, 255},     {0, 0, 0},
    {255, 128, 0},   {128, 0, 255},   {128, 128, 128}, {0, 128, 128},
};

static uint8_t patternIndex(uint32_t frame, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint8_t idx = static_cast<uint8_t>((x * 8u) / w);
    if (frame == 1u) {
        if (x >= 48u && x < 144u && y >= 48u && y < 144u)
            idx = 8u;
    } else if (frame >= 2u) {
        const uint32_t mx = w - 144u;
        if (x >= mx && x < mx + 96u && y >= 48u && y < 144u)
            idx = 8u;
        const uint32_t px = w / 4u, py = h / 3u, pw = w / 4u, ph = h / 6u;
        if (x >= px && x < px + pw && y >= py && y < py + ph)
            idx = (frame == 2u) ? 9u : 10u;
        if (frame == 3u && x >= 32u && x < 160u && y >= h - 160u && y < h - 32u)
            idx = 11u;
    }
    return idx;
}

static int refClamp(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

static RefYuv refBt709(const RefRgb &c, bool fullRange) {
    const double r = c.r, g = c.g, b = c.b;
    const double yn = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    const double cb = -0.114572 * r - 0.385428 * g + 0.5 * b;
    const double cr = 0.5 * r - 0.454153 * g - 0.045847 * b;
    const double y = fullRange ? yn : (16.0 + 219.0 * yn / 255.0);
    const double u = fullRange ? (128.0 + cb) : (128.0 + 224.0 * cb / 255.0);
    const double v = fullRange ? (128.0 + cr) : (128.0 + 224.0 * cr / 255.0);
    return {refClamp(static_cast<int>(y + 0.5)), refClamp(static_cast<int>(u + 0.5)),
            refClamp(static_cast<int>(v + 0.5))};
}

static int iabs(int v) { return v < 0 ? -v : v; }

static void runInputPatternCase(Codec codec, uint32_t width, EncodePixelFormat fmt,
                                bool fullRange) {
    constexpr uint32_t kHeight = 1080u;
    constexpr uint32_t kFrames = 4u;
    MockEncodeTransport transport;
    transport.allocFill = 0xA5u;  // poison input allocation so unfilled padding cannot hide

    EncodeConfig cfg{};
    cfg.codec = codec;
    cfg.width = width;
    cfg.height = kHeight;
    cfg.fpsNum = 60u;
    cfg.fpsDen = 1u;
    cfg.bitrateBps = 4000000u;
    cfg.maxBitrateBps = 6000000u;
    cfg.gopLength = 10u;
    cfg.fullRange = fullRange;

    EncodeSession session;
    assert(session.open(transport, cfg) == 0);
    const EncodeMemoryPlan &plan = session.memoryPlan();
    assert(plan.alignedWidth == width);  // both UU widths are 64-aligned
    assert(plan.alignedHeight == 1088u);
    assert(plan.inputPitch > plan.alignedWidth);  // 1728->1792, 1920->2048: stride padding exists
    assert(plan.inputRowBytes == plan.inputPitch);
    assert(transport.allocs.size() == 5u);
    auto &inputAlloc = *transport.allocs[2];
    assert(inputAlloc.mem.size() == plan.inputLumaSize + plan.inputChromaSize);

    const uint32_t srcStrideY = width + 96u;
    const uint32_t srcStrideUV = width + 32u;
    const uint32_t srcStrideBgra = width * 4u + 64u;
    std::vector<uint8_t> srcY(static_cast<size_t>(srcStrideY) * kHeight);
    std::vector<uint8_t> srcUV(static_cast<size_t>(srcStrideUV) * (kHeight / 2u));
    std::vector<uint8_t> srcBgra(static_cast<size_t>(srcStrideBgra) * kHeight);

    RefYuv paletteYuv[12];
    for (int i = 0; i < 12; ++i)
        paletteYuv[i] = refBt709(kPatternPalette[i], fullRange);

    uint64_t frameHashes[kFrames] = {};
    for (uint32_t f = 0; f < kFrames; ++f) {
        uint64_t h = 1469598103934665603ull;
        EncodeFrameInput in{};
        if (fmt == EncodePixelFormat::Nv12) {
            std::fill(srcY.begin(), srcY.end(), static_cast<uint8_t>(0xEE));
            std::fill(srcUV.begin(), srcUV.end(), static_cast<uint8_t>(0xDD));
            for (uint32_t y = 0; y < kHeight; ++y) {
                for (uint32_t x = 0; x < width; ++x) {
                    const RefYuv v = paletteYuv[patternIndex(f, x, y, width, kHeight)];
                    srcY[static_cast<size_t>(y) * srcStrideY + x] = static_cast<uint8_t>(v.y);
                    h ^= static_cast<uint8_t>(v.y);
                    h *= 1099511628211ull;
                    if ((y & 1u) == 0u && (x & 1u) == 0u) {
                        srcUV[static_cast<size_t>(y / 2u) * srcStrideUV + x] =
                            static_cast<uint8_t>(v.u);
                        srcUV[static_cast<size_t>(y / 2u) * srcStrideUV + x + 1u] =
                            static_cast<uint8_t>(v.v);
                    }
                }
            }
            in.format = EncodePixelFormat::Nv12;
            in.plane0 = srcY.data();
            in.stride0 = srcStrideY;
            in.plane1 = srcUV.data();
            in.stride1 = srcStrideUV;
        } else {
            std::fill(srcBgra.begin(), srcBgra.end(), static_cast<uint8_t>(0xC3));
            for (uint32_t y = 0; y < kHeight; ++y) {
                for (uint32_t x = 0; x < width; ++x) {
                    const RefRgb c = kPatternPalette[patternIndex(f, x, y, width, kHeight)];
                    uint8_t *p = srcBgra.data() + static_cast<size_t>(y) * srcStrideBgra + x * 4u;
                    p[0] = c.b;
                    p[1] = c.g;
                    p[2] = c.r;
                    p[3] = 255u;
                    h ^= c.r;
                    h *= 1099511628211ull;
                    h ^= c.g;
                    h *= 1099511628211ull;
                    h ^= c.b;
                    h *= 1099511628211ull;
                }
            }
            in.format = EncodePixelFormat::Bgra32;
            in.plane0 = srcBgra.data();
            in.stride0 = srcStrideBgra;
        }
        in.forceKeyFrame = false;
        frameHashes[f] = h;

        EncodeFrameOutput out{};
        assert(session.encodeFrame(in, out) == 0);
        assert(out.isIdr == (f == 0u));  // frames 1..3 are P frames referencing prior output
        assert(out.frameIndex == f);

        // Reconstruct the byte addresses the encoder will read from ENC_PARAMS.
        // Equal Y/UV element pitches would skip alternate UV rows and overrun the plane.
        unsigned paramsCount = 0;
        for (const auto &pkg : transport.submissions.back().pkgs) {
            if (pkg.cmd != kCmdEncParams)
                continue;
            ++paramsCount;
            const auto &p = pkg.payload;
            assert(p.size() == 11u);
            const uint64_t yVa = (uint64_t{p[2]} << 32) | p[3];
            const uint64_t uvVa = (uint64_t{p[4]} << 32) | p[5];
            const uint64_t uvStride = uint64_t{p[7]} * 2u;
            assert(yVa == inputAlloc.va && p[6] == plan.inputRowBytes);
            assert(uvVa == yVa + plan.inputLumaSize);
            assert(uvStride == plan.inputRowBytes);
            assert(uvVa + uvStride * (plan.alignedHeight / 2u) <= yVa + inputAlloc.mem.size());
        }
        assert(paramsCount == 1u);

        const uint8_t *dstY = inputAlloc.mem.data();
        const uint8_t *dstUV = dstY + plan.inputLumaSize;
        const uint32_t rowBytes = plan.inputRowBytes;
        for (uint32_t y = 0; y < plan.alignedHeight; ++y) {
            const uint8_t *row = dstY + static_cast<size_t>(y) * rowBytes;
            if (y >= kHeight) {
                assert(memcmp(row, dstY + static_cast<size_t>(kHeight - 1u) * rowBytes,
                              rowBytes) == 0);
                continue;
            }
            if (fmt == EncodePixelFormat::Nv12) {
                assert(memcmp(row, srcY.data() + static_cast<size_t>(y) * srcStrideY, width) == 0);
            } else {
                for (uint32_t x = 0; x < width; ++x) {
                    const RefYuv v = paletteYuv[patternIndex(f, x, y, width, kHeight)];
                    assert(iabs(static_cast<int>(row[x]) - v.y) <= 3);
                }
            }
            for (uint32_t x = width; x < rowBytes; ++x)
                assert(row[x] == row[width - 1u]);
        }
        const uint32_t uvH = kHeight / 2u;
        const uint32_t alignedUvH = plan.alignedHeight / 2u;
        for (uint32_t cy = 0; cy < alignedUvH; ++cy) {
            const uint8_t *row = dstUV + static_cast<size_t>(cy) * rowBytes;
            if (cy >= uvH) {
                assert(memcmp(row, dstUV + static_cast<size_t>(uvH - 1u) * rowBytes,
                              rowBytes) == 0);
                continue;
            }
            if (fmt == EncodePixelFormat::Nv12) {
                assert(memcmp(row, srcUV.data() + static_cast<size_t>(cy) * srcStrideUV, width) ==
                       0);
            } else {
                for (uint32_t x = 0; x < width; x += 2u) {
                    const RefRgb &c0 = kPatternPalette[patternIndex(f, x, cy * 2u, width, kHeight)];
                    const RefRgb &c1 =
                        kPatternPalette[patternIndex(f, x + 1u, cy * 2u, width, kHeight)];
                    const RefRgb &c2 =
                        kPatternPalette[patternIndex(f, x, cy * 2u + 1u, width, kHeight)];
                    const RefRgb &c3 =
                        kPatternPalette[patternIndex(f, x + 1u, cy * 2u + 1u, width, kHeight)];
                    const RefRgb avg{static_cast<uint8_t>((c0.r + c1.r + c2.r + c3.r + 2) >> 2),
                                     static_cast<uint8_t>((c0.g + c1.g + c2.g + c3.g + 2) >> 2),
                                     static_cast<uint8_t>((c0.b + c1.b + c2.b + c3.b + 2) >> 2)};
                    const RefYuv v = refBt709(avg, fullRange);
                    assert(iabs(static_cast<int>(row[x]) - v.u) <= 4);
                    assert(iabs(static_cast<int>(row[x + 1u]) - v.v) <= 4);
                }
            }
            for (uint32_t x = width; x < rowBytes; x += 2u) {
                assert(row[x] == row[width - 2u]);
                assert(row[x + 1u] == row[width - 1u]);
            }
        }
    }
    for (uint32_t i = 1; i < kFrames; ++i)
        assert(frameHashes[i] != frameHashes[i - 1u]);

    session.close();
    assert(!session.isOpen());
    assert(transport.liveAllocs() == 0u);
    printf("input-pattern: OK codec=%s %ux%u fmt=%s range=%s frames=%u\n",
           codec == Codec::Hevc ? "HEVC" : "H264", width, kHeight,
           fmt == EncodePixelFormat::Nv12 ? "NV12" : "BGRA32",
           fullRange ? "full" : "video", kFrames);
}

static void testInputSurfacePatterns() {
    runInputPatternCase(Codec::H264, 1728u, EncodePixelFormat::Nv12, false);
    runInputPatternCase(Codec::H264, 1728u, EncodePixelFormat::Nv12, true);
    runInputPatternCase(Codec::H264, 1920u, EncodePixelFormat::Nv12, false);
    runInputPatternCase(Codec::Hevc, 1728u, EncodePixelFormat::Nv12, false);
    runInputPatternCase(Codec::Hevc, 1920u, EncodePixelFormat::Nv12, false);
    runInputPatternCase(Codec::H264, 1728u, EncodePixelFormat::Bgra32, false);
    runInputPatternCase(Codec::H264, 1728u, EncodePixelFormat::Bgra32, true);
    runInputPatternCase(Codec::H264, 1920u, EncodePixelFormat::Bgra32, false);
    runInputPatternCase(Codec::Hevc, 1728u, EncodePixelFormat::Bgra32, false);
    runInputPatternCase(Codec::Hevc, 1920u, EncodePixelFormat::Bgra32, false);
}

void testWaitBoundedContract() {
    // Late retirement (waitBounded returns 1) must succeed without faulting the session.
    {
        MockEncodeTransport transport;
        EncodeSession session;
        EncodeConfig cfg{};
        cfg.codec = Codec::H264;
        cfg.width = 640;
        cfg.height = 480;
        cfg.waitTimeoutMs = 5u;
        assert(session.open(transport, cfg) == 0);

        transport.pollReturn = 0;
        transport.waitBoundedReturn = 1;
        std::vector<uint8_t> y(cfg.width * cfg.height, 64u);
        std::vector<uint8_t> uv(cfg.width * (cfg.height / 2), 128u);
        EncodeFrameInput in{EncodePixelFormat::Nv12, y.data(), cfg.width, uv.data(), cfg.width, false};
        EncodeFrameOutput out{};
        assert(session.encodeFrame(in, out) == 0);
        assert(transport.waitBoundedCalls == 1u);
        assert(!out.annexB.empty());

        transport.pollReturn = 1;
        session.close();
        assert(transport.liveAllocs() == 0u);
    }
    // Still pending (waitBounded returns 0) must return -ETIMEDOUT and fault the session.
    {
        MockEncodeTransport transport;
        EncodeSession session;
        EncodeConfig cfg{};
        cfg.codec = Codec::H264;
        cfg.width = 640;
        cfg.height = 480;
        cfg.waitTimeoutMs = 5u;
        assert(session.open(transport, cfg) == 0);

        transport.pollReturn = 0;
        transport.waitBoundedReturn = 0;
        std::vector<uint8_t> y(cfg.width * cfg.height, 64u);
        std::vector<uint8_t> uv(cfg.width * (cfg.height / 2), 128u);
        EncodeFrameInput in{EncodePixelFormat::Nv12, y.data(), cfg.width, uv.data(), cfg.width, false};
        EncodeFrameOutput out{};
        assert(session.encodeFrame(in, out) == -ETIMEDOUT);
        assert(transport.waitBoundedCalls == 1u);
        // Session is now faulted; subsequent encode must refuse cleanly.
        transport.pollReturn = 1;
        assert(session.encodeFrame(in, out) == -EINVAL);
        session.close();
        assert(transport.liveAllocs() == 0u);
    }
}

void testInputStrideValidation() {
    MockEncodeTransport transport;
    EncodeSession session;
    EncodeConfig cfg{};
    cfg.codec = Codec::H264;
    cfg.width = 64;
    cfg.height = 64;
    assert(session.open(transport, cfg) == 0);

    std::vector<uint8_t> y(cfg.width * cfg.height, 64u);
    std::vector<uint8_t> uv(cfg.width * (cfg.height / 2), 128u);
    std::vector<uint8_t> bgra(cfg.width * cfg.height * 4u, 128u);
    EncodeFrameOutput out{};

    EncodeFrameInput badY{EncodePixelFormat::Nv12, y.data(), cfg.width - 1u, uv.data(), cfg.width, false};
    assert(session.encodeFrame(badY, out) == -EINVAL);
    EncodeFrameInput badUv{EncodePixelFormat::Nv12, y.data(), cfg.width, uv.data(), cfg.width - 2u, false};
    assert(session.encodeFrame(badUv, out) == -EINVAL);
    EncodeFrameInput badZero{EncodePixelFormat::Nv12, y.data(), 0u, uv.data(), cfg.width, false};
    assert(session.encodeFrame(badZero, out) == -EINVAL);
    EncodeFrameInput badBgra{EncodePixelFormat::Bgra32, bgra.data(), cfg.width * 4u - 1u, nullptr, 0u, false};
    assert(session.encodeFrame(badBgra, out) == -EINVAL);
    session.close();
    assert(transport.liveAllocs() == 0u);

    // P010 stride validation
    cfg.codec = Codec::Hevc;
    cfg.bitDepth = 10u;
    assert(session.open(transport, cfg) == 0);
    std::vector<uint8_t> y10(cfg.width * 2u * cfg.height, 0u);
    std::vector<uint8_t> uv10(cfg.width * 2u * (cfg.height / 2), 0u);
    EncodeFrameInput badP010Y{EncodePixelFormat::P010, y10.data(), cfg.width * 2u - 2u, uv10.data(), cfg.width * 2u, false};
    assert(session.encodeFrame(badP010Y, out) == -EINVAL);
    EncodeFrameInput badP010Uv{EncodePixelFormat::P010, y10.data(), cfg.width * 2u, uv10.data(), cfg.width * 2u - 4u, false};
    assert(session.encodeFrame(badP010Uv, out) == -EINVAL);
    session.close();
    assert(transport.liveAllocs() == 0u);
}

void testBgraSse2BitExact() {
    static auto clampRef = [](int32_t v) -> uint8_t {
        return v < 0 ? 0u : (v > 255 ? 255u : static_cast<uint8_t>(v));
    };
    uint32_t seed = 0x12345678u;
    auto nextByte = [&]() -> uint8_t {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<uint8_t>(seed >> 24);
    };
    const uint32_t widths[] = {16u, 18u, 22u, 64u, 258u};
    for (uint32_t w : widths) {
        const uint32_t h = 18u;
        const uint32_t alignedH = 32u;
        const uint32_t dstStride = (w + 255u) & ~255u;
        const uint32_t srcStride = w * 4u + 16u;
        std::vector<uint8_t> bgra(static_cast<size_t>(srcStride) * h, 0xCCu);
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t *p = bgra.data() + static_cast<size_t>(y) * srcStride + x * 4u;
                if (y == 0 && x < 5) {
                    static const uint8_t corners[5][3] = {
                        {0, 0, 0}, {255, 255, 255}, {0, 0, 255}, {0, 255, 0}, {255, 0, 0}};
                    p[0] = corners[x][0];
                    p[1] = corners[x][1];
                    p[2] = corners[x][2];
                } else {
                    p[0] = nextByte();
                    p[1] = nextByte();
                    p[2] = nextByte();
                }
                p[3] = 255u;
            }
        }
        for (bool fullRange : {false, true}) {
            std::vector<uint8_t> gotY(static_cast<size_t>(dstStride) * alignedH, 0xA5u);
            std::vector<uint8_t> gotUV(static_cast<size_t>(dstStride) * (alignedH / 2u), 0xA5u);
            convertBgraToNv12(bgra.data(), srcStride, w, h, w, alignedH, fullRange,
                              gotY.data(), dstStride, gotUV.data(), dstStride);

            const int32_t yr = fullRange ? 54 : 47;
            const int32_t yg = fullRange ? 183 : 157;
            const int32_t yb = fullRange ? 18 : 16;
            const int32_t yOff = fullRange ? 0 : 16;
            const int32_t ur = fullRange ? -29 : -26;
            const int32_t ug = fullRange ? -99 : -86;
            const int32_t ub = fullRange ? 128 : 112;
            const int32_t vr = fullRange ? 128 : 112;
            const int32_t vg = fullRange ? -116 : -102;
            const int32_t vb = fullRange ? -12 : -10;

            for (uint32_t y = 0; y < alignedH; ++y) {
                const uint32_t sy = y < h ? y : (h - 1u);
                const uint8_t *srow = bgra.data() + static_cast<size_t>(sy) * srcStride;
                const uint8_t *drow = gotY.data() + static_cast<size_t>(y) * dstStride;
                for (uint32_t x = 0; x < dstStride; ++x) {
                    const uint32_t sx = x < w ? x : (w - 1u);
                    const int32_t b = srow[sx * 4u + 0u];
                    const int32_t g = srow[sx * 4u + 1u];
                    const int32_t r = srow[sx * 4u + 2u];
                    const uint8_t expY = clampRef(((yr * r + yg * g + yb * b + 128) >> 8) + yOff);
                    assert(drow[x] == expY);
                }
            }
            for (uint32_t cy = 0; cy < alignedH / 2u; ++cy) {
                const uint32_t scy = cy < h / 2u ? cy : (h / 2u - 1u);
                const uint8_t *r0 = bgra.data() + static_cast<size_t>(scy * 2u) * srcStride;
                const uint8_t *r1 = bgra.data() + static_cast<size_t>(scy * 2u + 1u) * srcStride;
                const uint8_t *drow = gotUV.data() + static_cast<size_t>(cy) * dstStride;
                for (uint32_t cx = 0; cx < dstStride; cx += 2u) {
                    const uint32_t sx = cx < w ? cx : (w - 2u);
                    const uint32_t p0 = sx * 4u;
                    const uint32_t p1 = (sx + 1u) * 4u;
                    const int32_t b = (r0[p0 + 0] + r0[p1 + 0] + r1[p0 + 0] + r1[p1 + 0] + 2) >> 2;
                    const int32_t g = (r0[p0 + 1] + r0[p1 + 1] + r1[p0 + 1] + r1[p1 + 1] + 2) >> 2;
                    const int32_t r = (r0[p0 + 2] + r0[p1 + 2] + r1[p0 + 2] + r1[p1 + 2] + 2) >> 2;
                    assert(drow[cx + 0u] == clampRef(((ur * r + ug * g + ub * b + 128) >> 8) + 128));
                    assert(drow[cx + 1u] == clampRef(((vr * r + vg * g + vb * b + 128) >> 8) + 128));
                }
            }
        }
    }
}

void testBgraMatrixModesAndPollYield() {
    static auto clampRef = [](int32_t v) -> uint8_t {
        return v < 0 ? 0u : (v > 255 ? 255u : static_cast<uint8_t>(v));
    };
    struct MatrixCase {
        uint32_t matrix;
        bool fullRange;
        int32_t yr, yg, yb, yOff;
        int32_t ur, ug, ub;
        int32_t vr, vg, vb;
    };
    const MatrixCase cases[] = {
        {1u, false, 47, 157, 16, 16, -26, -86, 112, 112, -102, -10},   // BT.709 video
        {1u, true,  54, 183, 18,  0, -29, -99, 128, 128, -116, -12},   // BT.709 full
        {6u, false, 66, 129, 25, 16, -38, -74, 112, 112,  -94, -18},   // BT.601 video
        {6u, true,  77, 150, 29,  0, -43, -85, 128, 128, -107, -21},   // BT.601 full
        {9u, false, 58, 149, 13, 16, -31, -81, 112, 112, -103,  -9},   // BT.2020 video
        {9u, true,  67, 174, 15,  0, -36, -92, 128, 128, -118, -10},   // BT.2020 full
    };
    const uint32_t w = 22u, h = 4u, alignedH = 16u, dstStride = 256u, srcStride = w * 4u + 16u;
    std::vector<uint8_t> bgra(static_cast<size_t>(srcStride) * h, 0u);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t *p = bgra.data() + static_cast<size_t>(y) * srcStride + x * 4u;
            if (x < 4u) {
                const uint8_t g = static_cast<uint8_t>(x * 80u);  // pure gray -> exact UV=128
                p[0] = g; p[1] = g; p[2] = g;
            } else {
                p[0] = static_cast<uint8_t>((x * 53u + y * 17u) & 0xFFu);
                p[1] = static_cast<uint8_t>((x * 97u + y * 31u) & 0xFFu);
                p[2] = static_cast<uint8_t>((x * 131u + y * 43u) & 0xFFu);
            }
            p[3] = 255u;
        }
    }
    for (const auto &mc : cases) {
        std::vector<uint8_t> gotY(static_cast<size_t>(dstStride) * alignedH, 0xA5u);
        std::vector<uint8_t> gotUV(static_cast<size_t>(dstStride) * (alignedH / 2u), 0xA5u);
        convertBgraToNv12WithMatrix(bgra.data(), srcStride, w, h, w, alignedH, mc.fullRange,
                                    mc.matrix, gotY.data(), dstStride, gotUV.data(), dstStride);
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t *srow = bgra.data() + static_cast<size_t>(y) * srcStride;
            const uint8_t *drow = gotY.data() + static_cast<size_t>(y) * dstStride;
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t expY = clampRef(
                    ((mc.yr * srow[x * 4u + 2u] + mc.yg * srow[x * 4u + 1u] +
                      mc.yb * srow[x * 4u + 0u] + 128) >> 8) + mc.yOff);
                assert(drow[x] == expY);
            }
        }
        for (uint32_t cy = 0; cy < h / 2u; ++cy) {
            const uint8_t *r0 = bgra.data() + static_cast<size_t>(cy * 2u) * srcStride;
            const uint8_t *r1 = bgra.data() + static_cast<size_t>(cy * 2u + 1u) * srcStride;
            const uint8_t *drow = gotUV.data() + static_cast<size_t>(cy) * dstStride;
            for (uint32_t cx = 0; cx < w; cx += 2u) {
                const uint32_t p0 = cx * 4u, p1 = (cx + 1u) * 4u;
                const int32_t b = (r0[p0 + 0] + r0[p1 + 0] + r1[p0 + 0] + r1[p1 + 0] + 2) >> 2;
                const int32_t g = (r0[p0 + 1] + r0[p1 + 1] + r1[p0 + 1] + r1[p1 + 1] + 2) >> 2;
                const int32_t r = (r0[p0 + 2] + r0[p1 + 2] + r1[p0 + 2] + r1[p1 + 2] + 2) >> 2;
                assert(drow[cx + 0u] == clampRef(((mc.ur * r + mc.ug * g + mc.ub * b + 128) >> 8) + 128));
                assert(drow[cx + 1u] == clampRef(((mc.vr * r + mc.vg * g + mc.vb * b + 128) >> 8) + 128));
                if (cx < 4u) {
                    assert(drow[cx + 0u] == 128u);
                    assert(drow[cx + 1u] == 128u);
                }
            }
        }
    }

    // Verify pollYield receives monotonic attempt indices 0, 1, 2, ...
    MockEncodeTransport transport;
    EncodeSession session;
    EncodeConfig cfg{};
    cfg.codec = Codec::H264;
    cfg.width = 640;
    cfg.height = 480;
    cfg.waitTimeoutMs = 4u;
    assert(session.open(transport, cfg) == 0);
    transport.pollAttempts.clear();
    transport.pollReturn = 0;
    transport.waitBoundedReturn = 1;
    std::vector<uint8_t> y(cfg.width * cfg.height, 64u);
    std::vector<uint8_t> uv(cfg.width * (cfg.height / 2), 128u);
    EncodeFrameInput in{EncodePixelFormat::Nv12, y.data(), cfg.width, uv.data(), cfg.width, false};
    EncodeFrameOutput out{};
    assert(session.encodeFrame(in, out) == 0);
    assert(transport.pollAttempts.size() == 4u);
    for (uint32_t i = 0; i < 4u; ++i)
        assert(transport.pollAttempts[i] == i);
    transport.pollReturn = 1;
    session.close();
    assert(transport.liveAllocs() == 0u);
}

void testVbvClampAndCeilFps() {
    assert(ceilFps(2997u, 100u) == 30u);
    assert(ceilFps(5994u, 100u) == 60u);
    assert(ceilFps(30u, 1u) == 30u);
    assert(ceilFps(0u, 1u) == 30u);
    assert(ceilFps(60u, 0u) == 60u);

    MockEncodeTransport transport;
    EncodeSession session;
    EncodeConfig cfg{};
    cfg.codec = Codec::H264;
    cfg.width = 640;
    cfg.height = 480;
    cfg.bitrateBps = 50000000u;
    cfg.vbvBufferMs = 100000u;  // 5e9 bits > UINT32_MAX -> must clamp, never wrap
    assert(session.open(transport, cfg) == 0);
    bool sawRcLayerInit = false;
    for (const auto &pkg : transport.submissions.front().pkgs) {
        if (pkg.cmd == kCmdRcLayerInit) {
            sawRcLayerInit = true;
            assert(pkg.payload[4] == 0xFFFFFFFFu);
        }
    }
    assert(sawRcLayerInit);
    const EncodeConfig old = session.config();
    assert(session.reconfigureRateControl(12000000u, 18000000u, RateControlMode::Cbr,
                                          750u, 60000u, 1001u) == 0);
    assert(session.config().vbvBufferMs == 750u);
    assert(session.config().fpsNum == 60000u && session.config().fpsDen == 1001u);
    const EncodeConfig updated = session.config();
    transport.failNextSubmit = true;
    assert(session.reconfigureRateControl(9000000u, 11000000u, RateControlMode::Vbr,
                                          300u, 24u, 1u) == -EIO);
    assert(memcmp(&session.config(), &updated, sizeof(updated)) == 0);
    assert(memcmp(&old, &session.config(), sizeof(old)) != 0);
    session.close();
    assert(transport.liveAllocs() == 0u);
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
    testAsyncDoubleBuffering();
    testDirectUploadAndFallback();
    testInputSurfacePatterns();
    testHevcMain10P010Flow();
    testWaitBoundedContract();
    testInputStrideValidation();
    testBgraSse2BitExact();
    testBgraMatrixModesAndPollYield();
    testVbvClampAndCeilFps();
    testFaultPaths();
    printf("test_phx_vcn_enc_session: OK (H.264 + HEVC + HEVC Main10 P010 + parser cross-check + input-pattern stride/padding reference + DPB ping-pong + RC reconfig + faults)\n");
    return 0;
}
