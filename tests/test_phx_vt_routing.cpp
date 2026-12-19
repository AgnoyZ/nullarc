//
//  test_phx_vt_routing.cpp — deterministic offline tests for the VideoToolbox routing candidate:
//  registration/profile selection and fallback, NV12/P010 pixel-buffer geometry and content,
//  session routing, seek/reconfiguration, stale-frame rejection, and failure cleanup.
//
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "vcn/phx_vcn_coherent_arena.h"
#include "vcn/phx_vcn_gpuvm_budget.h"
#include "vcn/phx_vt_routing.h"

using namespace phx_vcn;
using namespace phx_vcn::vt;

namespace {

FormatDescription makeFormat(Codec codec, Profile profile, uint32_t width, uint32_t height,
                             uint8_t bitDepth) {
    FormatDescription format{};
    format.codec = codec;
    format.profile = profile;
    format.codedWidth = width;
    format.codedHeight = height;
    format.displayWidth = width;
    format.displayHeight = height;
    format.bitDepth = bitDepth;
    return format;
}

struct MockControls {
    bool failConfigure = false;
    int failDecodeAt = -1;
    int failFlush = 0;
    bool emitStaleOnce = false;
    bool emitWrongPlanOnce = false;
};

struct MockState {
    MockControls controls;
    int configureCalls = 0;
    int decodeCalls = 0;
    int flushCalls = 0;
    int releaseCalls = 0;
    FormatDescription lastFormat{};
    PixelBufferPlan lastPlan{};
};

class MockBackend : public Backend {
public:
    explicit MockBackend(std::shared_ptr<MockState> state) : state_(std::move(state)) {}

    int configure(const FormatDescription &format, const PixelBufferPlan &plan) override {
        ++state_->configureCalls;
        if (state_->controls.failConfigure)
            return -EIO;
        state_->lastFormat = format;
        state_->lastPlan = plan;
        plan_ = plan;
        return 0;
    }

    int decode(const EncodedFrame &frame, OutputFrame &output) override {
        const int call = state_->decodeCalls++;
        if (state_->controls.failDecodeAt == call)
            return -EIO;

        OutputFrame result{};
        result.generation = frame.generation;
        if (state_->controls.emitStaleOnce) {
            result.generation = frame.generation - 1u;
            state_->controls.emitStaleOnce = false;
        }
        result.pts = frame.pts;
        result.frameIndex = static_cast<uint32_t>(call);
        result.keyframe = frame.keyframe;
        result.plan = state_->controls.emitWrongPlanOnce ? PixelBufferPlan{} : plan_;
        state_->controls.emitWrongPlanOnce = false;
        if (!result.plan.valid()) {
            output = std::move(result);
            return 0;
        }
        result.storage.assign(static_cast<size_t>(result.plan.totalSize), 0);
        assert(fillPixelBufferPattern(result.storage, result.plan, static_cast<uint32_t>(call) + 1u));
        output = std::move(result);
        return 0;
    }

    int flush() override {
        ++state_->flushCalls;
        return state_->controls.failFlush;
    }

    int release() override {
        ++state_->releaseCalls;
        return 0;
    }

private:
    std::shared_ptr<MockState> state_;
    PixelBufferPlan plan_{};
};

BackendFactory makeFactory(const std::shared_ptr<MockState> &state) {
    return [state]() -> std::unique_ptr<Backend> {
        return std::unique_ptr<Backend>(new MockBackend(state));
    };
}

Registry makeRegistry(const std::shared_ptr<MockState> &state) {
    Registry registry;
    assert(addVcnDecoderSet(registry, makeFactory(state)));
    return registry;
}

DecoderRegistration makeRegistration(const std::string &id, Codec codec, uint32_t profileMask,
                                     uint8_t maxBitDepth, uint32_t maxWidth, uint32_t maxHeight,
                                     PixelFormat outputFormat, bool hardware, int32_t rating) {
    DecoderRegistration registration{};
    registration.implementationId = id;
    registration.codec = codec;
    registration.profileMask = profileMask;
    registration.maxBitDepth = maxBitDepth;
    registration.maxWidth = maxWidth;
    registration.maxHeight = maxHeight;
    registration.hardwareAccelerated = hardware;
    registration.rating = rating;
    registration.outputFormat = outputFormat;
    return registration;
}

void testRegistrationSelectionAndFallback() {
    auto state = std::make_shared<MockState>();
    Registry registry = makeRegistry(state);
    assert(registry.count() == 10u);

    const FormatDescription avcHigh = makeFormat(Codec::Avc1, Profile::AvcHigh, 1920, 1080, 8);
    RouteResult route = registry.route(avcHigh);
    assert(route.selected);
    assert(route.index == 0);
    assert(strcmp(route.reason, "selected") == 0);
    assert(registry.at(route.index)->outputFormat == PixelFormat::Nv12);
    assert(registry.at(route.index)->maxWidth == 4096u);

    const FormatDescription hevcMain = makeFormat(Codec::Hvc1, Profile::HevcMain, 1920, 1080, 8);
    route = registry.route(hevcMain);
    assert(route.selected && route.index == 1);
    assert(registry.at(route.index)->outputFormat == PixelFormat::Nv12);

    const FormatDescription hevcMain10 = makeFormat(Codec::Hvc1, Profile::HevcMain10, 3840, 2160, 10);
    route = registry.route(hevcMain10);
    assert(route.selected && route.index == 2);
    assert(registry.at(route.index)->outputFormat == PixelFormat::P010);

    const FormatDescription vp9Profile0 = makeFormat(Codec::Vp9, Profile::Vp9Profile0, 1920, 1080, 8);
    route = registry.route(vp9Profile0);
    assert(route.selected && route.index == 3);
    assert(registry.at(route.index)->outputFormat == PixelFormat::Nv12);

    const FormatDescription vp9Profile2 = makeFormat(Codec::Vp9, Profile::Vp9Profile2, 1920, 1080, 10);
    route = registry.route(vp9Profile2);
    assert(route.selected && route.index == 4);
    assert(registry.at(route.index)->outputFormat == PixelFormat::P010);

    const FormatDescription av1Main8 = makeFormat(Codec::Av1, Profile::Av1Main, 1920, 1080, 8);
    route = registry.route(av1Main8);
    assert(route.selected && route.index == 5);
    assert(registry.at(route.index)->outputFormat == PixelFormat::Nv12);

    const FormatDescription av1Main10 = makeFormat(Codec::Av1, Profile::Av1Main, 1920, 1080, 10);
    route = registry.route(av1Main10);
    assert(route.selected && route.index == 6);
    assert(registry.at(route.index)->outputFormat == PixelFormat::P010);

    // In-band HLS/fMP4 sample entries (avc3 / hev1) route to their own registrations without
    // disturbing the canonical avc1 / hvc1 / vp09 / av01 indices. Both in-band parameter sets and
    // out-of-band avcC/hvcC form descriptions route.
    FormatDescription avc3InBand = makeFormat(Codec::Avc3, Profile::AvcHigh, 1920, 1080, 8);
    avc3InBand.inBandParameterSets = true;
    route = registry.route(avc3InBand);
    assert(route.selected && route.index == 7);
    assert(registry.at(route.index)->outputFormat == PixelFormat::Nv12);
    assert(strcmp(codecName(Codec::Avc3), "avc3") == 0);
    assert(fourcc(Codec::Avc3) == 0x61766333u);

    const FormatDescription avc3OutOfBand = makeFormat(Codec::Avc3, Profile::AvcMain, 3840, 2160, 8);
    route = registry.route(avc3OutOfBand);
    assert(route.selected && route.index == 7);
    FormatDescription avc1InBand = makeFormat(Codec::Avc1, Profile::AvcHigh, 1920, 1080, 8);
    avc1InBand.inBandParameterSets = true;
    route = registry.route(avc1InBand);
    assert(!route.selected && strcmp(route.reason, "invalid-format") == 0);
    FormatDescription hvc1InBand = makeFormat(Codec::Hvc1, Profile::HevcMain, 1920, 1080, 8);
    hvc1InBand.inBandParameterSets = true;
    route = registry.route(hvc1InBand);
    assert(!route.selected && strcmp(route.reason, "invalid-format") == 0);

    FormatDescription hev1Main = makeFormat(Codec::Hev1, Profile::HevcMain, 1920, 1080, 8);
    hev1Main.inBandParameterSets = true;
    route = registry.route(hev1Main);
    assert(route.selected && route.index == 8);
    assert(registry.at(route.index)->outputFormat == PixelFormat::Nv12);
    assert(strcmp(codecName(Codec::Hev1), "hev1") == 0);
    assert(fourcc(Codec::Hev1) == 0x68657631u);

    FormatDescription hev1Main10 = makeFormat(Codec::Hev1, Profile::HevcMain10, 3840, 2160, 10);
    hev1Main10.inBandParameterSets = true;
    route = registry.route(hev1Main10);
    assert(route.selected && route.index == 9);
    assert(registry.at(route.index)->outputFormat == PixelFormat::P010);

    // In-band avc3 is still 8-bit 4:2:0 only, and avc3/hev1 formats remain codec-matched.
    FormatDescription avc3TenBit = makeFormat(Codec::Avc3, Profile::AvcHigh, 1920, 1080, 10);
    route = registry.route(avc3TenBit);
    assert(!route.selected && strcmp(route.reason, "bit-depth-not-supported") == 0);

    const FormatDescription wrongCodec = makeFormat(Codec::Avc1, Profile::HevcMain, 1920, 1080, 8);
    route = registry.route(wrongCodec);
    assert(!route.selected && strcmp(route.reason, "invalid-format") == 0);

    // H.264 High 10 is a real profile this candidate does not support.
    const FormatDescription avc10 = makeFormat(Codec::Avc1, Profile::AvcHigh, 1920, 1080, 10);
    route = registry.route(avc10);
    assert(!route.selected && route.index == -1);
    assert(strcmp(route.reason, "bit-depth-not-supported") == 0);

    const FormatDescription hevc12 = makeFormat(Codec::Hvc1, Profile::HevcMain10, 1920, 1080, 12);
    route = registry.route(hevc12);
    assert(!route.selected);
    assert(strcmp(route.reason, "bit-depth-not-supported") == 0);

    const FormatDescription tooWide = makeFormat(Codec::Hvc1, Profile::HevcMain, 8194, 1080, 8);
    route = registry.route(tooWide);
    assert(!route.selected);
    assert(strcmp(route.reason, "dimensions-out-of-range") == 0);

    Registry empty;
    route = empty.route(avcHigh);
    assert(!route.selected);
    assert(strcmp(route.reason, "codec-not-registered") == 0);

    Registry narrow;
    assert(narrow.add(makeRegistration("only.baseline", Codec::Avc1, profileBit(Profile::AvcBaseline),
                                       8, 4096, 4096, PixelFormat::Nv12, true, 1000)) == 0);
    route = narrow.route(avcHigh);
    assert(!route.selected);
    assert(strcmp(route.reason, "profile-not-supported") == 0);

    // A hardware decoder wins over a higher-rated software one, and a higher rating wins among
    // hardware decoders. Equal candidates keep registration order.
    Registry priority;
    assert(priority.add(makeRegistration("sw.fast", Codec::Avc1, profileBit(Profile::AvcHigh), 8,
                                         4096, 4096, PixelFormat::Nv12, false, 5000)) == 0);
    assert(priority.add(makeRegistration("hw.slow", Codec::Avc1, profileBit(Profile::AvcHigh), 8,
                                         4096, 4096, PixelFormat::Nv12, true, 1000)) == 0);
    assert(priority.add(makeRegistration("hw.fast", Codec::Avc1, profileBit(Profile::AvcHigh), 8,
                                         4096, 4096, PixelFormat::Nv12, true, 1500)) == 0);
    route = priority.route(avcHigh);
    assert(route.selected && route.index == 2);
    assert(priority.at(route.index)->implementationId == "hw.fast");

    assert(priority.add(makeRegistration("hw.fast", Codec::Avc1, profileBit(Profile::AvcHigh), 8,
                                         4096, 4096, PixelFormat::Nv12, true, 1500)) == -EEXIST);
}

void testPixelBufferPlans() {
    const FormatDescription avc = makeFormat(Codec::Avc1, Profile::AvcHigh, 320, 240, 8);
    PixelBufferPlan plan{};
    assert(computePixelBufferPlan(avc, PixelFormat::Nv12, plan));
    assert(plan.valid());
    assert(plan.format == PixelFormat::Nv12);
    assert(plan.lumaStride == 512u);
    assert(plan.chromaStride == 512u);
    assert(plan.alignedHeight == 256u);
    assert(plan.chromaOffset == 512u * 256u);
    assert(plan.lumaSize == 131072u);
    assert(plan.chromaSize == 65536u);
    assert(plan.totalSize == 196608u);
    assert(cvPixelFormatType(plan.format) == 0x34323076u);

    const FormatDescription main10 = makeFormat(Codec::Hvc1, Profile::HevcMain10, 320, 240, 10);
    PixelBufferPlan p010{};
    assert(computePixelBufferPlan(main10, PixelFormat::P010, p010));
    assert(p010.valid());
    assert(p010.format == PixelFormat::P010);
    assert(p010.lumaStride == 768u);
    assert(p010.chromaStride == 768u);
    assert(p010.alignedHeight == 256u);
    assert(p010.chromaOffset == 196608u);
    assert(p010.lumaSize == 196608u);
    assert(p010.chromaSize == 98304u);
    assert(p010.totalSize == 294912u);
    assert(cvPixelFormatType(p010.format) == 0x78343230u);

    // The same stream dithered into NV12 keeps the 64-row 10-bit alignment.
    PixelBufferPlan dithered{};
    assert(computePixelBufferPlan(main10, PixelFormat::Nv12, dithered));
    assert(dithered.lumaStride == 512u);
    assert(dithered.alignedHeight == 256u);

    // P010 is not a legal H.264 or 8-bit HEVC output.
    assert(!computePixelBufferPlan(avc, PixelFormat::P010, plan));
    const FormatDescription hevcMain = makeFormat(Codec::Hvc1, Profile::HevcMain, 320, 240, 8);
    assert(!computePixelBufferPlan(hevcMain, PixelFormat::P010, plan));
    FormatDescription avc3 = makeFormat(Codec::Avc3, Profile::AvcHigh, 320, 240, 8);
    avc3.inBandParameterSets = true;
    assert(!computePixelBufferPlan(avc3, PixelFormat::P010, plan));
    assert(computePixelBufferPlan(avc3, PixelFormat::Nv12, plan));
    assert(plan.lumaStride == 512u && plan.alignedHeight == 256u);
    const FormatDescription hev1Main10 =
        makeFormat(Codec::Hev1, Profile::HevcMain10, 320, 240, 10);
    assert(computePixelBufferPlan(hev1Main10, PixelFormat::P010, p010));
    assert(p010.lumaStride == 768u && p010.alignedHeight == 256u);
    const FormatDescription hev1Main = makeFormat(Codec::Hev1, Profile::HevcMain, 320, 240, 8);
    assert(!computePixelBufferPlan(hev1Main, PixelFormat::P010, plan));

    // Crop rectangle is carried through untouched.
    FormatDescription cropped = makeFormat(Codec::Hvc1, Profile::HevcMain, 1920, 1088, 8);
    cropped.displayHeight = 1080;
    assert(computePixelBufferPlan(cropped, PixelFormat::Nv12, plan));
    assert(plan.displayWidth == 1920u && plan.displayHeight == 1080u);
    assert(plan.cropTop == 0u);
    assert(plan.alignedHeight == 1088u);
    assert(plan.lumaStride == 2048u);

    FormatDescription invalid = makeFormat(Codec::Avc1, Profile::AvcHigh, 321, 240, 8);
    assert(!invalid.valid());
    assert(!computePixelBufferPlan(invalid, PixelFormat::Nv12, plan));
    invalid = makeFormat(Codec::Avc1, Profile::AvcHigh, 320, 240, 8);
    invalid.displayWidth = 321;
    assert(!invalid.valid());
    invalid = makeFormat(Codec::Avc1, Profile::AvcHigh, 320, 240, 8);
    invalid.cropLeft = 2;
    assert(!invalid.valid());
    invalid = makeFormat(Codec::Avc1, Profile::Unsupported, 320, 240, 8);
    assert(!invalid.valid());
}

void testPatternFill() {
    const FormatDescription avc = makeFormat(Codec::Avc1, Profile::AvcHigh, 320, 240, 8);
    PixelBufferPlan plan{};
    assert(computePixelBufferPlan(avc, PixelFormat::Nv12, plan));
    std::vector<uint8_t> storage(static_cast<size_t>(plan.totalSize), 0xaa);
    assert(fillPixelBufferPattern(storage, plan, 1));
    assert(storage[0] == static_cast<uint8_t>(17u));
    assert(storage[1] == static_cast<uint8_t>(18u));
    assert(storage[320] == 0u); // row padding stays zero
    assert(storage[plan.chromaOffset] == 9u);
    assert(storage[plan.chromaOffset + 1] == 64u + 13u);

    std::vector<uint8_t> tooSmall(16);
    assert(!fillPixelBufferPattern(tooSmall, plan, 1));

    const FormatDescription main10 = makeFormat(Codec::Hvc1, Profile::HevcMain10, 320, 240, 10);
    PixelBufferPlan p010{};
    assert(computePixelBufferPlan(main10, PixelFormat::P010, p010));
    std::vector<uint8_t> p010Storage(static_cast<size_t>(p010.totalSize), 0);
    assert(fillPixelBufferPattern(p010Storage, p010, 1));
    const uint16_t first = static_cast<uint16_t>(p010Storage[0] | (p010Storage[1] << 8));
    assert(first == static_cast<uint16_t>((17u & 0x3ffu) << 6));
    assert(p010Storage[640] == 0u); // row padding after 320 samples * 2 bytes
}

void testSessionOutputsNv12AndP010() {
    auto state = std::make_shared<MockState>();
    Registry registry = makeRegistry(state);
    const uint8_t data[16] = {0};

    Session session(registry, 4);
    const FormatDescription avc = makeFormat(Codec::Avc1, Profile::AvcHigh, 320, 240, 8);
    assert(session.create(avc) == 0);
    assert(session.state() == SessionState::Ready);
    assert(session.generation() == 1u);
    assert(session.registrationIndex() == 0);
    assert(state->configureCalls == 1);
    assert(samePlan(state->lastPlan, session.plan()));

    assert(session.decode(data, sizeof data, 100, true) == 0);
    OutputFrame out{};
    assert(session.popFrame(out));
    assert(out.generation == 1u);
    assert(out.pts == 100u);
    assert(out.frameIndex == 0u);
    assert(out.keyframe);
    assert(out.plan.format == PixelFormat::Nv12);
    assert(out.plan.lumaStride == 512u);
    assert(out.storage.size() == out.plan.totalSize);
    assert(out.storage[0] == static_cast<uint8_t>(17u));
    assert(session.deliveredFrames() == 1u);
    assert(session.queuedFrames() == 0u);

    assert(session.decode(data, sizeof data, 200, false) == 0);
    assert(session.popFrame(out));
    assert(out.pts == 200u);
    assert(out.frameIndex == 1u);
    assert(out.storage[0] == static_cast<uint8_t>(34u));
    assert(session.deliveredFrames() == 2u);
    assert(session.close() == 0);
    assert(session.state() == SessionState::Closed);
    assert(state->releaseCalls == 1);
    assert(session.close() == 0);
    assert(state->releaseCalls == 1);

    // Bounded queue: the third frame is refused before the backend is called.
    Session bounded(registry, 2);
    assert(bounded.create(avc) == 0);
    assert(bounded.decode(data, sizeof data, 1, true) == 0);
    assert(bounded.decode(data, sizeof data, 2, true) == 0);
    const int before = state->decodeCalls;
    assert(bounded.decode(data, sizeof data, 3, true) == -EAGAIN);
    assert(state->decodeCalls == before);
    assert(bounded.queuedFrames() == 2u);
    assert(bounded.popFrame(out));
    assert(bounded.decode(data, sizeof data, 4, true) == 0);
    assert(bounded.close() == 0);

    // HEVC Main10 is routed to P010.
    Session hevc(registry, 4);
    const FormatDescription main10 = makeFormat(Codec::Hvc1, Profile::HevcMain10, 320, 240, 10);
    assert(hevc.create(main10) == 0);
    assert(hevc.registrationIndex() == 2);
    assert(hevc.plan().format == PixelFormat::P010);
    const uint32_t expectedSeed = static_cast<uint32_t>(state->decodeCalls) + 1u;
    assert(hevc.decode(data, sizeof data, 300, true) == 0);
    assert(hevc.popFrame(out));
    assert(out.plan.format == PixelFormat::P010);
    assert(out.plan.lumaStride == 768u);
    const uint16_t first = static_cast<uint16_t>(out.storage[0] | (out.storage[1] << 8));
    assert(first == static_cast<uint16_t>(((expectedSeed * 17u) & 0x3ffu) << 6));
    assert(hevc.close() == 0);

    // An unsupported format never reaches a backend.
    Session unsupported(registry, 4);
    const FormatDescription bad = makeFormat(Codec::Hvc1, Profile::HevcMain10, 320, 240, 12);
    const int configures = state->configureCalls;
    assert(unsupported.create(bad) == -ENODEV);
    assert(unsupported.state() == SessionState::Faulted);
    assert(unsupported.fault() == -ENODEV);
    assert(strcmp(unsupported.lastRouteReason(), "bit-depth-not-supported") == 0);
    assert(state->configureCalls == configures);
    assert(unsupported.close() == 0);
}

void testSeekAndReconfigure() {
    auto state = std::make_shared<MockState>();
    Registry registry = makeRegistry(state);
    const uint8_t data[16] = {0};

    Session session(registry, 8);
    const FormatDescription avc = makeFormat(Codec::Avc1, Profile::AvcHigh, 320, 240, 8);
    assert(session.create(avc) == 0);
    assert(session.decode(data, sizeof data, 10, true) == 0);
    assert(session.decode(data, sizeof data, 20, false) == 0);
    assert(session.queuedFrames() == 2u);
    const uint64_t oldGeneration = session.generation();

    assert(session.seek() == 0);
    assert(session.generation() == oldGeneration + 1u);
    assert(state->flushCalls == 1);
    assert(session.queuedFrames() == 0u);
    assert(session.droppedOnSeekFrames() == 2u);
    assert(session.seekCount() == 1u);

    OutputFrame out{};
    assert(!session.popFrame(out));
    const int before = state->decodeCalls;
    assert(session.decodeAtGeneration(oldGeneration, data, sizeof data, 30, false) == -ESTALE);
    assert(state->decodeCalls == before);
    assert(session.droppedStaleFrames() == 1u);

    assert(session.decode(data, sizeof data, 40, false) == 0);
    assert(session.popFrame(out));
    assert(out.generation == oldGeneration + 1u);
    assert(out.pts == 40u);

    // A backend that answers with a pre-seek generation is dropped, not queued.
    state->controls.emitStaleOnce = true;
    assert(session.decode(data, sizeof data, 50, false) == 0);
    assert(session.queuedFrames() == 0u);
    assert(session.droppedStaleFrames() == 2u);
    assert(!session.popFrame(out));

    // Reconfiguration releases the old backend before configuring the new format.
    const FormatDescription main10 = makeFormat(Codec::Hvc1, Profile::HevcMain10, 640, 360, 10);
    assert(session.reconfigure(main10) == 0);
    assert(session.state() == SessionState::Ready);
    assert(session.registrationIndex() == 2);
    assert(session.plan().format == PixelFormat::P010);
    assert(session.plan().lumaStride == 1280u);
    assert(session.plan().alignedHeight == 384u);
    assert(state->releaseCalls == 1);
    assert(session.generation() == oldGeneration + 2u);
    assert(session.decode(data, sizeof data, 60, true) == 0);
    assert(session.popFrame(out));
    assert(out.plan.format == PixelFormat::P010);

    // Unsupported reconfiguration cleans up and cannot surface the previous format.
    const FormatDescription bad = makeFormat(Codec::Hvc1, Profile::HevcMain10, 640, 360, 12);
    const uint64_t lastGoodGeneration = session.generation();
    assert(session.reconfigure(bad) == -ENODEV);
    assert(session.state() == SessionState::Faulted);
    assert(session.fault() == -ENODEV);
    assert(session.queuedFrames() == 0u);
    assert(state->releaseCalls == 2);
    assert(!session.popFrame(out));
    assert(session.generation() == lastGoodGeneration + 1u);
    assert(session.decode(data, sizeof data, 70, true) == -EINVAL);
    assert(session.close() == 0);
    assert(session.close() == 0);
}

void testFailureCleanup() {
    const uint8_t data[16] = {0};
    const FormatDescription avc = makeFormat(Codec::Avc1, Profile::AvcHigh, 320, 240, 8);

    {
        auto state = std::make_shared<MockState>();
        state->controls.failConfigure = true;
        Registry registry = makeRegistry(state);
        Session session(registry);
        assert(session.create(avc) == -EIO);
        assert(session.state() == SessionState::Faulted);
        assert(session.fault() == -EIO);
        assert(session.queuedFrames() == 0u);
        assert(state->releaseCalls == 1);
        assert(session.close() == 0);
        assert(state->releaseCalls == 1);
    }

    {
        auto state = std::make_shared<MockState>();
        Registry registry = makeRegistry(state);
        Session session(registry);
        assert(session.create(avc) == 0);
        assert(session.decode(data, sizeof data, 1, true) == 0);
        assert(session.queuedFrames() == 1u);
        state->controls.failDecodeAt = 1; // second decode call
        assert(session.decode(data, sizeof data, 2, false) == -EIO);
        assert(session.state() == SessionState::Faulted);
        assert(session.fault() == -EIO);
        assert(session.queuedFrames() == 0u);
        OutputFrame out{};
        assert(!session.popFrame(out));
        assert(state->releaseCalls == 1);
        assert(session.close() == 0);
        assert(session.close() == 0);
        assert(state->releaseCalls == 1);
    }

    {
        auto state = std::make_shared<MockState>();
        Registry registry = makeRegistry(state);
        Session session(registry);
        assert(session.create(avc) == 0);
        state->controls.emitWrongPlanOnce = true;
        assert(session.decode(data, sizeof data, 1, true) == -EBADMSG);
        assert(session.state() == SessionState::Faulted);
        assert(state->releaseCalls == 1);
        OutputFrame out{};
        assert(!session.popFrame(out));
        assert(session.close() == 0);
    }

    {
        auto state = std::make_shared<MockState>();
        Registry registry = makeRegistry(state);
        Session session(registry);
        assert(session.create(avc) == 0);
        assert(session.decode(nullptr, 0, 1, true) == -EINVAL);
        assert(session.state() == SessionState::Ready);
        assert(session.decode(data, sizeof data, 1, true) == 0);
        assert(session.close() == 0);
    }

    {
        auto state = std::make_shared<MockState>();
        state->controls.failFlush = -EIO;
        Registry registry = makeRegistry(state);
        Session session(registry);
        assert(session.create(avc) == 0);
        assert(session.decode(data, sizeof data, 1, true) == 0);
        assert(session.seek() == -EIO);
        assert(session.state() == SessionState::Faulted);
        assert(session.queuedFrames() == 0u);
        assert(state->releaseCalls == 1);
        assert(session.close() == 0);
    }
}

void testInBandCodecsAndGpuVmBudgets() {
    auto state = std::make_shared<MockState>();
    Registry registry = makeRegistry(state);

    // 4K HEVC Main10 hev1 routes to the P010 Main10 registration and plans a 3840x2176 frame.
    FormatDescription hev1 = makeFormat(Codec::Hev1, Profile::HevcMain10, 3840, 2160, 10);
    hev1.inBandParameterSets = true;
    hev1.maxRefFrames = 3;
    RouteResult route = registry.route(hev1);
    assert(route.selected && route.index == 9);
    PixelBufferPlan hev1Plan{};
    assert(computePixelBufferPlan(hev1, PixelFormat::P010, hev1Plan));
    assert(hev1Plan.valid());
    assert(hev1Plan.lumaStride == 7680u);
    assert(hev1Plan.alignedHeight == 2176u);

    // Coherent 128 MiB refuses 4K HEVC Main10 (refs >= 3); dynamic GPUVM accepts against the
    // quotas and the live pool budget, and fails closed when the pool is too small.
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 3,
                                     PHXN_VCN_MAX_MC_ARENA) == 0);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 3) == 3);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 3, 3ull << 30) == 3);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 3, 100ull << 20) == 0);

    // 4K AV1 8/10-bit (refs = 8) routes to the Main8/Main10 registrations, is refused coherent,
    // and fits dynamic GPUVM with a 3 GiB pool (refused with a 128 MiB pool).
    FormatDescription av1Main8 = makeFormat(Codec::Av1, Profile::Av1Main, 3840, 2160, 8);
    route = registry.route(av1Main8);
    assert(route.selected && route.index == 5);
    FormatDescription av1Main10 = makeFormat(Codec::Av1, Profile::Av1Main, 3840, 2160, 10);
    route = registry.route(av1Main10);
    assert(route.selected && route.index == 6);
    PixelBufferPlan av1Plan{};
    assert(computePixelBufferPlan(av1Main10, PixelFormat::P010, av1Plan));
    assert(av1Plan.valid() && av1Plan.alignedHeight == 2176u);

    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, 10, 8,
                                     PHXN_VCN_MAX_MC_ARENA) == 0);
    assert(coherentDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, 8, 8,
                                     PHXN_VCN_MAX_MC_ARENA) == 0);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, 10, 8) == 8);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, 8, 8) == 8);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, 10, 8, 3ull << 30) == 8);
    assert(gpuVmDpbSlotsForStream(PHXN_VCN_CODEC_AV1, 3840, 2160, 10, 8, 128ull << 20) == 0);
}

} // namespace

int main() {
    testRegistrationSelectionAndFallback();
    testPixelBufferPlans();
    testPatternFill();
    testSessionOutputsNv12AndP010();
    testSeekAndReconfigure();
    testFailureCleanup();
    testInBandCodecsAndGpuVmBudgets();
    printf("test_phx_vt_routing: all checks passed\n");
    return 0;
}