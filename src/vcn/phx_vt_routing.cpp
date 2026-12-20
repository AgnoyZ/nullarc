//
//  phx_vt_routing.cpp — offline VideoToolbox registration/session routing and pixel-buffer plans.
//
#include "phx_vt_routing.h"

#include <errno.h>
#include <string.h>

#include <algorithm>
#include <utility>

namespace phx_vcn {
namespace vt {
namespace {

constexpr uint32_t kRowAlignment = 256u;
constexpr uint32_t kMaxDimension = 16384u;
constexpr uint32_t kNaturalNv12Bits = 10u;

bool alignUp64(uint64_t value, uint64_t alignment, uint64_t &out) {
    if (alignment == 0 || (alignment & (alignment - 1u)) != 0)
        return false;
    const uint64_t mask = alignment - 1u;
    if (value > UINT64_MAX - mask)
        return false;
    out = (value + mask) & ~mask;
    return true;
}

// The most specific reason a format did not select a registration.
const char *fallbackReason(const std::vector<DecoderRegistration> &entries,
                           const FormatDescription &format) {
    bool anyCodec = false;
    bool anyProfile = false;
    bool anyDepth = false;
    bool anyDimensions = false;
    for (const DecoderRegistration &entry : entries) {
        if (entry.codec != format.codec)
            continue;
        anyCodec = true;
        if ((entry.profileMask & profileBit(format.profile)) == 0)
            continue;
        anyProfile = true;
        if (format.bitDepth > entry.maxBitDepth)
            continue;
        anyDepth = true;
        if (format.codedWidth > entry.maxWidth || format.codedHeight > entry.maxHeight)
            continue;
        anyDimensions = true;
    }
    if (!anyCodec)
        return "codec-not-registered";
    if (!anyProfile)
        return "profile-not-supported";
    if (!anyDepth)
        return "bit-depth-not-supported";
    if (!anyDimensions)
        return "dimensions-out-of-range";
    return "pixel-format-not-supported";
}

bool betterRegistration(const DecoderRegistration &candidate, const DecoderRegistration &best,
                        const FormatDescription &format) {
    if (candidate.hardwareAccelerated != best.hardwareAccelerated)
        return candidate.hardwareAccelerated;
    if (candidate.rating != best.rating)
        return candidate.rating > best.rating;
    const bool candidateExact = candidate.maxBitDepth == format.bitDepth;
    const bool bestExact = best.maxBitDepth == format.bitDepth;
    if (candidateExact != bestExact)
        return candidateExact;
    const bool candidateNatural =
        (format.bitDepth >= kNaturalNv12Bits) ? (candidate.outputFormat == PixelFormat::P010)
                                              : (candidate.outputFormat == PixelFormat::Nv12);
    const bool bestNatural =
        (format.bitDepth >= kNaturalNv12Bits) ? (best.outputFormat == PixelFormat::P010)
                                              : (best.outputFormat == PixelFormat::Nv12);
    return candidateNatural && !bestNatural;
}

} // namespace

uint32_t fourcc(Codec codec) {
    return static_cast<uint32_t>(codec);
}

const char *codecName(Codec codec) {
    switch (codec) {
    case Codec::Avc1:
        return "avc1";
    case Codec::Avc3:
        return "avc3";
    case Codec::Hvc1:
        return "hvc1";
    case Codec::Hev1:
        return "hev1";
    case Codec::Vp9:
        return "vp09";
    case Codec::Av1:
        return "av01";
    }
    return "unknown";
}

const char *profileName(Profile profile) {
    switch (profile) {
    case Profile::AvcBaseline:
        return "avc-baseline";
    case Profile::AvcMain:
        return "avc-main";
    case Profile::AvcHigh:
        return "avc-high";
    case Profile::HevcMain:
        return "hevc-main";
    case Profile::HevcMain10:
        return "hevc-main10";
    case Profile::Vp9Profile0:
        return "vp9-profile0";
    case Profile::Vp9Profile2:
        return "vp9-profile2";
    case Profile::Av1Main:
        return "av1-main";
    case Profile::Unsupported:
        return "unsupported";
    }
    return "unknown";
}

bool isH264Profile(Profile profile) {
    return profile == Profile::AvcBaseline || profile == Profile::AvcMain || profile == Profile::AvcHigh;
}

bool isHevcProfile(Profile profile) {
    return profile == Profile::HevcMain || profile == Profile::HevcMain10;
}

bool isVp9Profile(Profile profile) {
    return profile == Profile::Vp9Profile0 || profile == Profile::Vp9Profile2;
}

bool isAv1Profile(Profile profile) {
    return profile == Profile::Av1Main;
}

const char *pixelFormatName(PixelFormat format) {
    switch (format) {
    case PixelFormat::Nv12:
        return "nv12";
    case PixelFormat::P010:
        return "p010";
    }
    return "unknown";
}

uint32_t cvPixelFormatType(PixelFormat format) {
    switch (format) {
    case PixelFormat::Nv12:
        return 0x34323076u; // '420v'
    case PixelFormat::P010:
        return 0x78343230u; // 'x420'
    }
    return 0;
}

bool FormatDescription::valid() const {
    if (codedWidth == 0 || codedHeight == 0)
        return false;
    if (codedWidth > kMaxDimension || codedHeight > kMaxDimension)
        return false;
    if ((codedWidth & 1u) != 0 || (codedHeight & 1u) != 0)
        return false; // 4:2:0
    if (displayWidth == 0 || displayHeight == 0)
        return false;
    if (displayWidth > codedWidth || displayHeight > codedHeight)
        return false;
    if (cropLeft > codedWidth - displayWidth || cropTop > codedHeight - displayHeight)
        return false;
    if ((cropLeft & 1u) != 0)
        return false; // chroma is horizontally subsampled
    if (chromaFormat != 1)
        return false;
    if (bitDepth == 0 || bitDepth > 16)
        return false;
    // avc1 / hvc1 are out-of-band sample entries (avcC / hvcC only); only avc3 / hev1 may carry
    // parameter sets in-band.
    if ((codec == Codec::Avc1 || codec == Codec::Hvc1) && inBandParameterSets)
        return false;
    if (isH264Profile(profile))
        return codec == Codec::Avc1 || codec == Codec::Avc3;
    if (isHevcProfile(profile))
        return codec == Codec::Hvc1 || codec == Codec::Hev1;
    if (isVp9Profile(profile))
        return codec == Codec::Vp9;
    if (isAv1Profile(profile))
        return codec == Codec::Av1;
    return false;
}

bool parseVpccConfig(const uint8_t *data, size_t size, uint32_t width, uint32_t height,
                     FormatDescription &out) {
    out = FormatDescription{};
    if (!data || size < 12u || width == 0 || height == 0)
        return false;
    // ISO/IEC 14496-15 VPCodecConfigurationBox ('vpcC') version 1 FullBox:
    //   [0] version (=1), [1..3] flags (=0), [4] profile, [5] level,
    //   [6] bitDepth(4) | chromaSubsampling(3) | videoFullRangeFlag(1),
    //   [7] colourPrimaries, [8] transferCharacteristics, [9] matrixCoefficients,
    //   [10..11] codecInitializationDataSize (big-endian; must fit within the box).
    const uint8_t version = data[0];
    if (version != 1u || data[1] != 0u || data[2] != 0u || data[3] != 0u)
        return false;
    const uint8_t profile = data[4];
    const uint8_t bitDepth = static_cast<uint8_t>((data[6] >> 4) & 0x0fu);
    const uint8_t chroma = static_cast<uint8_t>((data[6] >> 1) & 0x07u);
    const bool fullRange = (data[6] & 0x01u) != 0u;
    const uint16_t initSize =
        static_cast<uint16_t>((static_cast<uint16_t>(data[10]) << 8) | data[11]);
    if (12u + static_cast<size_t>(initSize) > size)
        return false;
    // VP9 chromaSubsampling in vpcC: 0 = 4:2:0 vertical, 1 = 4:2:0 colocated with luma.
    // 2 = 4:2:2, 3 = 4:4:4 (unsupported on VCN 4.0.2).
    if (chroma != 0u && chroma != 1u)
        return false;

    Profile vtProfile = Profile::Unsupported;
    if (profile == 0u && bitDepth == 8u) {
        vtProfile = Profile::Vp9Profile0;
    } else if (profile == 2u && bitDepth == 10u) {
        vtProfile = Profile::Vp9Profile2;
    } else {
        return false;
    }

    FormatDescription desc{};
    desc.codec = Codec::Vp9;
    desc.profile = vtProfile;
    desc.codedWidth = width;
    desc.codedHeight = height;
    desc.displayWidth = width;
    desc.displayHeight = height;
    desc.bitDepth = bitDepth;
    desc.chromaFormat = 1u;
    desc.maxRefFrames = 8u;
    desc.fullRange = fullRange;
    if (!desc.valid())
        return false;
    out = desc;
    return true;
}

bool parseAv1cConfig(const uint8_t *data, size_t size, uint32_t width, uint32_t height,
                     bool fullRange, FormatDescription &out) {
    out = FormatDescription{};
    if (!data || size < 4u || width == 0 || height == 0)
        return false;
    // AV1 Codec Configuration Record ('av1C'):
    //   [0] marker(1)=1 | version(7)=1  -> 0x81
    //   [1] seq_profile(3) | seq_level_idx_0(5)
    //   [2] seq_tier_0(1) | high_bitdepth(1) | twelve_bit(1) | monochrome(1)
    //       | chroma_subsampling_x(1) | chroma_subsampling_y(1) | chroma_sample_position(2)
    //   [3] reserved(3)=0 | initial_presentation_delay_present(1) |
    //       initial_presentation_delay_minus_one(4) if present, else reserved(4)=0
    if (data[0] != 0x81u)
        return false;
    if ((data[3] & 0xe0u) != 0u)
        return false;
    if ((data[3] & 0x10u) == 0u && (data[3] & 0x0fu) != 0u)
        return false;
    const uint8_t seqProfile = static_cast<uint8_t>((data[1] >> 5) & 0x07u);
    const bool highBitdepth = (data[2] & 0x40u) != 0u;
    const bool twelveBit = (data[2] & 0x20u) != 0u;
    const bool monochrome = (data[2] & 0x10u) != 0u;
    const bool subsamplingX = (data[2] & 0x08u) != 0u;
    const bool subsamplingY = (data[2] & 0x04u) != 0u;
    const uint8_t chromaSamplePos = static_cast<uint8_t>(data[2] & 0x03u);

    // VCN 4.0.2 accepts AV1 Main Profile (0), 8-bit or 10-bit 4:2:0 only.
    if (seqProfile != 0u || twelveBit || monochrome || !subsamplingX || !subsamplingY ||
        chromaSamplePos == 3u)
        return false;

    const uint8_t bitDepth = highBitdepth ? 10u : 8u;
    FormatDescription desc{};
    desc.codec = Codec::Av1;
    desc.profile = Profile::Av1Main;
    desc.codedWidth = width;
    desc.codedHeight = height;
    desc.displayWidth = width;
    desc.displayHeight = height;
    desc.bitDepth = bitDepth;
    desc.chromaFormat = 1u;
    desc.maxRefFrames = 8u;
    desc.fullRange = fullRange;
    if (!desc.valid())
        return false;
    out = desc;
    return true;
}

int Registry::add(const DecoderRegistration &registration) {
    if (registration.implementationId.empty() || registration.profileMask == 0 ||
        registration.maxBitDepth == 0 || registration.maxWidth == 0 || registration.maxHeight == 0 ||
        registration.rating < 0)
        return -EINVAL;
    if (registration.codec != Codec::Avc1 && registration.codec != Codec::Avc3 &&
        registration.codec != Codec::Hvc1 && registration.codec != Codec::Hev1 &&
        registration.codec != Codec::Vp9 && registration.codec != Codec::Av1)
        return -EINVAL;
    for (const DecoderRegistration &entry : entries_) {
        if (entry.codec == registration.codec &&
            entry.implementationId == registration.implementationId)
            return -EEXIST;
    }
    entries_.push_back(registration);
    return 0;
}

RouteResult Registry::route(const FormatDescription &format) const {
    RouteResult result{};
    if (!format.valid()) {
        result.reason = "invalid-format";
        return result;
    }
    int best = -1;
    for (size_t i = 0; i < entries_.size(); ++i) {
        const DecoderRegistration &entry = entries_[i];
        if (entry.codec != format.codec)
            continue;
        if ((entry.profileMask & profileBit(format.profile)) == 0)
            continue;
        if (format.bitDepth > entry.maxBitDepth)
            continue;
        if (format.codedWidth > entry.maxWidth || format.codedHeight > entry.maxHeight)
            continue;
        if (entry.outputFormat == PixelFormat::P010 &&
            (format.codec == Codec::Avc1 || format.codec == Codec::Avc3 || format.bitDepth < 10))
            continue;
        if (entry.outputFormat == PixelFormat::Nv12 && format.bitDepth > 10)
            continue;
        if (best < 0 || betterRegistration(entry, entries_[static_cast<size_t>(best)], format))
            best = static_cast<int>(i);
    }
    if (best < 0) {
        result.reason = fallbackReason(entries_, format);
        return result;
    }
    result.selected = true;
    result.index = best;
    result.reason = "selected";
    return result;
}

const DecoderRegistration *Registry::at(int index) const {
    if (index < 0 || static_cast<size_t>(index) >= entries_.size())
        return nullptr;
    return &entries_[static_cast<size_t>(index)];
}

bool addVcnDecoderSet(Registry &registry, const BackendFactory &factory) {
    auto add = [&](const char *id, Codec codec, uint32_t profileMask, uint8_t maxBitDepth,
                   uint32_t maxWidth, uint32_t maxHeight, PixelFormat outputFormat) {
        DecoderRegistration registration{};
        registration.implementationId = id;
        registration.codec = codec;
        registration.profileMask = profileMask;
        registration.maxBitDepth = maxBitDepth;
        registration.maxWidth = maxWidth;
        registration.maxHeight = maxHeight;
        registration.hardwareAccelerated = true;
        registration.rating = 1000;
        registration.outputFormat = outputFormat;
        registration.factory = factory;
        return registry.add(registration) == 0;
    };
    const uint32_t avcProfiles = profileBit(Profile::AvcBaseline) | profileBit(Profile::AvcMain) |
                                 profileBit(Profile::AvcHigh);
    return add("org.nullarc.vt.vcn.avc", Codec::Avc1, avcProfiles, 8, 4096, 4096,
               PixelFormat::Nv12) &&
           add("org.nullarc.vt.vcn.hevc", Codec::Hvc1, profileBit(Profile::HevcMain), 8, 8192, 8192,
               PixelFormat::Nv12) &&
           add("org.nullarc.vt.vcn.hevc.main10", Codec::Hvc1, profileBit(Profile::HevcMain10), 10,
               8192, 8192, PixelFormat::P010) &&
           add("org.nullarc.vt.vcn.vp9.profile0", Codec::Vp9, profileBit(Profile::Vp9Profile0), 8,
               8192, 8192, PixelFormat::Nv12) &&
           add("org.nullarc.vt.vcn.vp9.profile2", Codec::Vp9, profileBit(Profile::Vp9Profile2), 10,
               8192, 8192, PixelFormat::P010) &&
           add("org.nullarc.vt.vcn.av1.main8", Codec::Av1, profileBit(Profile::Av1Main), 8,
               8192, 8192, PixelFormat::Nv12) &&
           add("org.nullarc.vt.vcn.av1.main10", Codec::Av1, profileBit(Profile::Av1Main), 10,
               8192, 8192, PixelFormat::P010) &&
           // In-band HLS/fMP4 sample entries (avc3 / hev1), mirroring NMXVT_Register().
           add("org.nullarc.vt.vcn.avc3", Codec::Avc3, avcProfiles, 8, 4096, 4096,
               PixelFormat::Nv12) &&
           add("org.nullarc.vt.vcn.hev1", Codec::Hev1, profileBit(Profile::HevcMain), 8, 8192, 8192,
               PixelFormat::Nv12) &&
           add("org.nullarc.vt.vcn.hev1.main10", Codec::Hev1, profileBit(Profile::HevcMain10), 10,
               8192, 8192, PixelFormat::P010);
}

bool computePixelBufferPlan(const FormatDescription &format, PixelFormat pixelFormat,
                            PixelBufferPlan &planOut) {
    planOut = PixelBufferPlan{};
    if (!format.valid())
        return false;
    if (pixelFormat == PixelFormat::P010 &&
        (format.codec == Codec::Avc1 || format.codec == Codec::Avc3 || format.bitDepth < 10))
        return false;
    if (pixelFormat == PixelFormat::Nv12 && format.bitDepth > 10)
        return false;

    const uint32_t bytesPerSample = (pixelFormat == PixelFormat::P010) ? 2u : 1u;
    uint64_t pitch = 0;
    if (!alignUp64(static_cast<uint64_t>(format.codedWidth) * bytesPerSample, kRowAlignment, pitch))
        return false;
    if (pitch == 0 || pitch > UINT32_MAX)
        return false;

    // Decoders align the coded height to 32 for H.264/8-bit HEVC and to 64 for 10-bit HEVC, VP9 and
    // AV1 (Mesa ac_vcn_dec_dpb_alignment), whether 10-bit is kept as P010 or dithered into NV12.
    const uint32_t heightAlignment =
        (((format.codec == Codec::Hvc1 || format.codec == Codec::Hev1) && format.bitDepth == 10) ||
         format.codec == Codec::Vp9 || format.codec == Codec::Av1)
            ? 64u
            : 32u;
    uint64_t alignedHeight = 0;
    if (!alignUp64(format.codedHeight, heightAlignment, alignedHeight))
        return false;
    if (alignedHeight == 0 || alignedHeight > UINT32_MAX || (alignedHeight & 1u) != 0)
        return false;

    const uint64_t lumaSize = pitch * alignedHeight;
    const uint64_t chromaSize = pitch * (alignedHeight / 2u);
    if (lumaSize == 0 || chromaSize == 0 || lumaSize > UINT32_MAX || chromaSize > UINT32_MAX)
        return false;
    uint64_t totalSize = 0;
    if (!alignUp64(lumaSize + chromaSize, kRowAlignment, totalSize))
        return false;

    planOut.format = pixelFormat;
    planOut.codedWidth = format.codedWidth;
    planOut.codedHeight = format.codedHeight;
    planOut.displayWidth = format.displayWidth;
    planOut.displayHeight = format.displayHeight;
    planOut.cropLeft = format.cropLeft;
    planOut.cropTop = format.cropTop;
    planOut.lumaStride = static_cast<uint32_t>(pitch);
    planOut.chromaStride = static_cast<uint32_t>(pitch);
    planOut.alignedHeight = static_cast<uint32_t>(alignedHeight);
    planOut.chromaOffset = static_cast<uint32_t>(lumaSize);
    planOut.lumaSize = lumaSize;
    planOut.chromaSize = chromaSize;
    planOut.totalSize = totalSize;
    return true;
}

bool PixelBufferPlan::valid() const {
    if (codedWidth == 0 || codedHeight == 0)
        return false;
    if (displayWidth == 0 || displayHeight == 0)
        return false;
    if (displayWidth > codedWidth || displayHeight > codedHeight)
        return false;
    if (cropLeft > codedWidth - displayWidth || cropTop > codedHeight - displayHeight)
        return false;
    if (lumaStride == 0 || chromaStride == 0)
        return false;
    if ((lumaStride % kRowAlignment) != 0 || (chromaStride % kRowAlignment) != 0)
        return false;
    if (chromaStride != lumaStride)
        return false;
    if (alignedHeight < codedHeight || (alignedHeight & 1u) != 0)
        return false;
    const uint32_t bytesPerSample = (format == PixelFormat::P010) ? 2u : 1u;
    if (static_cast<uint64_t>(lumaStride) < static_cast<uint64_t>(codedWidth) * bytesPerSample)
        return false;
    if (chromaOffset != lumaSize)
        return false;
    if (lumaSize != static_cast<uint64_t>(lumaStride) * alignedHeight)
        return false;
    if (chromaSize != static_cast<uint64_t>(chromaStride) * (alignedHeight / 2u))
        return false;
    if (totalSize < lumaSize + chromaSize)
        return false;
    if ((totalSize % kRowAlignment) != 0)
        return false;
    return true;
}

bool samePlan(const PixelBufferPlan &a, const PixelBufferPlan &b) {
    return a.format == b.format && a.codedWidth == b.codedWidth && a.codedHeight == b.codedHeight &&
           a.displayWidth == b.displayWidth && a.displayHeight == b.displayHeight &&
           a.cropLeft == b.cropLeft && a.cropTop == b.cropTop && a.lumaStride == b.lumaStride &&
           a.chromaStride == b.chromaStride && a.alignedHeight == b.alignedHeight &&
           a.chromaOffset == b.chromaOffset && a.lumaSize == b.lumaSize &&
           a.chromaSize == b.chromaSize && a.totalSize == b.totalSize;
}

bool fillPixelBufferPattern(std::vector<uint8_t> &storage, const PixelBufferPlan &plan,
                            uint32_t seed) {
    if (!plan.valid() || storage.size() < plan.totalSize)
        return false;
    std::fill(storage.begin(), storage.begin() + static_cast<std::ptrdiff_t>(plan.totalSize), 0);

    const uint32_t displayWidth = plan.displayWidth;
    const uint32_t displayHeight = plan.displayHeight;
    const uint32_t cropLeft = plan.cropLeft;
    const uint32_t cropTop = plan.cropTop;
    if (cropLeft + displayWidth > plan.codedWidth || cropTop + displayHeight > plan.codedHeight)
        return false;

    if (plan.format == PixelFormat::Nv12) {
        for (uint32_t y = 0; y < displayHeight; ++y) {
            uint8_t *row = storage.data() + static_cast<size_t>(cropTop + y) * plan.lumaStride + cropLeft;
            for (uint32_t x = 0; x < displayWidth; ++x)
                row[x] = static_cast<uint8_t>((x + y + seed * 17u) & 0xffu);
        }
        const uint32_t chromaLeft = cropLeft / 2u;
        const uint32_t chromaTop = cropTop / 2u;
        const uint32_t chromaCols = (displayWidth + 1u) / 2u;
        const uint32_t chromaRows = (displayHeight + 1u) / 2u;
        for (uint32_t y = 0; y < chromaRows; ++y) {
            uint8_t *row = storage.data() + plan.chromaOffset +
                           static_cast<size_t>(chromaTop + y) * plan.chromaStride;
            for (uint32_t x = 0; x < chromaCols; ++x) {
                row[2u * (chromaLeft + x)] =
                    static_cast<uint8_t>((x + y + seed * 9u) & 0xffu);
                row[2u * (chromaLeft + x) + 1u] =
                    static_cast<uint8_t>((x + y + seed * 13u + 64u) & 0xffu);
            }
        }
        return true;
    }

    // P010: 16-bit little-endian, MSB-aligned 10-bit samples.
    for (uint32_t y = 0; y < displayHeight; ++y) {
        uint8_t *row = storage.data() + static_cast<size_t>(cropTop + y) * plan.lumaStride +
                       2u * cropLeft;
        for (uint32_t x = 0; x < displayWidth; ++x) {
            const uint16_t sample = static_cast<uint16_t>(((x + y + seed * 17u) & 0x3ffu) << 6);
            row[2u * x] = static_cast<uint8_t>(sample & 0xffu);
            row[2u * x + 1u] = static_cast<uint8_t>(sample >> 8);
        }
    }
    const uint32_t chromaLeft = cropLeft / 2u;
    const uint32_t chromaTop = cropTop / 2u;
    const uint32_t chromaCols = (displayWidth + 1u) / 2u;
    const uint32_t chromaRows = (displayHeight + 1u) / 2u;
    for (uint32_t y = 0; y < chromaRows; ++y) {
        uint8_t *row = storage.data() + plan.chromaOffset +
                       static_cast<size_t>(chromaTop + y) * plan.chromaStride;
        for (uint32_t x = 0; x < chromaCols; ++x) {
            const uint16_t u = static_cast<uint16_t>((((x + y + seed * 9u) & 0x3ffu)) << 6);
            const uint16_t v = static_cast<uint16_t>((((x + y + seed * 13u) & 0x3ffu)) << 6);
            uint8_t *p = row + 4u * (chromaLeft + x);
            p[0] = static_cast<uint8_t>(u & 0xffu);
            p[1] = static_cast<uint8_t>(u >> 8);
            p[2] = static_cast<uint8_t>(v & 0xffu);
            p[3] = static_cast<uint8_t>(v >> 8);
        }
    }
    return true;
}

namespace {

bool copyLinearPlanes(const uint8_t *luma, uint32_t lumaStride, uint32_t lumaRows,
                      const uint8_t *chroma, uint32_t chromaStride, uint32_t chromaRows,
                      const PixelBufferPlan &plan, const OutputSink &sink) {
    if (!plan.valid() || !sink.valid() || !luma || !chroma)
        return false;
    if (lumaStride == 0 || chromaStride == 0)
        return false;
    const uint32_t lumaCopyRows = std::min({plan.alignedHeight, lumaRows,
                                            static_cast<uint32_t>(sink.lumaRows)});
    const uint32_t chromaCopyRows = std::min({plan.alignedHeight / 2u, chromaRows,
                                              static_cast<uint32_t>(sink.chromaRows)});
    const size_t lumaBytes = std::min({static_cast<size_t>(plan.lumaStride),
                                       static_cast<size_t>(lumaStride), sink.lumaStride});
    const size_t chromaBytes = std::min({static_cast<size_t>(plan.chromaStride),
                                         static_cast<size_t>(chromaStride), sink.chromaStride});
    if (lumaBytes == 0 || chromaBytes == 0)
        return false;
    for (uint32_t y = 0; y < lumaCopyRows; ++y) {
        memcpy(sink.luma + static_cast<size_t>(y) * sink.lumaStride,
               luma + static_cast<size_t>(y) * lumaStride, lumaBytes);
    }
    for (uint32_t y = 0; y < chromaCopyRows; ++y) {
        memcpy(sink.chroma + static_cast<size_t>(y) * sink.chromaStride,
               chroma + static_cast<size_t>(y) * chromaStride, chromaBytes);
    }
    return true;
}

} // namespace

bool copyPlanesToOutputSink(const uint8_t *luma, uint32_t lumaStride, uint32_t lumaRows,
                            const uint8_t *chroma, uint32_t chromaStride, uint32_t chromaRows,
                            const PixelBufferPlan &plan, const OutputSink &sink) {
    return copyLinearPlanes(luma, lumaStride, lumaRows, chroma, chromaStride, chromaRows, plan,
                            sink);
}

bool copyStorageToOutputSink(const std::vector<uint8_t> &storage, const PixelBufferPlan &plan,
                             const OutputSink &sink) {
    if (!plan.valid() || !sink.valid() || storage.size() < plan.totalSize)
        return false;
    const uint8_t *luma = storage.data();
    const uint8_t *chroma = storage.data() + plan.chromaOffset;
    return copyLinearPlanes(luma, plan.lumaStride, plan.alignedHeight, chroma, plan.chromaStride,
                            plan.alignedHeight / 2u, plan, sink);
}

Session::Session(const Registry &registry, uint32_t maxQueuedFrames)
    : registry_(registry), maxQueuedFrames_(maxQueuedFrames == 0 ? 1u : maxQueuedFrames) {}

Session::~Session() {
    (void)close();
}

const DecoderRegistration *Session::registration() const {
    return registry_.at(registrationIndex_);
}

int Session::create(const FormatDescription &format) {
    if (state_ == SessionState::Ready)
        return -EALREADY;
    if (state_ == SessionState::Faulted)
        return -EINVAL;

    fault_ = 0;
    generation_ = 0;
    registrationIndex_ = -1;
    format_ = FormatDescription{};
    plan_ = PixelBufferPlan{};
    lastRouteReason_ = "";
    queue_.clear();
    if (backend_) {
        (void)backend_->release();
        backend_.reset();
    }

    const int rc = routeAndStart(format);
    if (rc != 0) {
        state_ = SessionState::Faulted;
        fault_ = rc;
        return rc;
    }
    ++generation_;
    state_ = SessionState::Ready;
    return 0;
}

int Session::routeAndStart(const FormatDescription &format) {
    const RouteResult route = registry_.route(format);
    lastRouteReason_ = route.reason;
    if (!route.selected)
        return -ENODEV;
    const DecoderRegistration *selected = registry_.at(route.index);
    if (!selected || !selected->factory)
        return -ENOSYS;

    PixelBufferPlan plan{};
    if (!computePixelBufferPlan(format, selected->outputFormat, plan))
        return -EINVAL;

    std::unique_ptr<Backend> backend = selected->factory();
    if (!backend)
        return -ENOMEM;
    const int rc = backend->configure(format, plan);
    if (rc != 0) {
        (void)backend->release();
        return rc;
    }
    backend_ = std::move(backend);
    registrationIndex_ = route.index;
    format_ = format;
    plan_ = plan;
    return 0;
}

int Session::decode(const uint8_t *data, size_t size, uint64_t pts, bool keyframe) {
    return decodeAtGeneration(generation_, data, size, pts, keyframe);
}

int Session::decodeAtGeneration(uint64_t generation, const uint8_t *data, size_t size, uint64_t pts,
                                bool keyframe) {
    return decodeInternal(generation, data, size, pts, keyframe, nullptr);
}

int Session::decodeTo(const uint8_t *data, size_t size, uint64_t pts, bool keyframe,
                      const OutputSink &sink) {
    return decodeToAtGeneration(generation_, data, size, pts, keyframe, sink);
}

int Session::decodeToAtGeneration(uint64_t generation, const uint8_t *data, size_t size,
                                  uint64_t pts, bool keyframe, const OutputSink &sink) {
    if (!sink.valid())
        return -EINVAL;
    return decodeInternal(generation, data, size, pts, keyframe, &sink);
}

int Session::decodeInternal(uint64_t generation, const uint8_t *data, size_t size, uint64_t pts,
                            bool keyframe, const OutputSink *sink) {
    if (state_ != SessionState::Ready || !backend_) {
        fault_ = -EINVAL;
        return -EINVAL;
    }
    if (!data || size == 0)
        return -EINVAL;
    if (generation != generation_) {
        ++droppedStaleFrames_;
        return -ESTALE;
    }
    if (queue_.size() >= maxQueuedFrames_)
        return -EAGAIN;

    EncodedFrame input{};
    input.data = data;
    input.size = size;
    input.pts = pts;
    input.keyframe = keyframe;
    input.generation = generation;

    OutputFrame output{};
    const int rc = sink ? backend_->decodeTo(input, *sink, output)
                        : backend_->decode(input, output);
    if (rc != 0)
        return fail(rc);
    ++submittedFrames_;

    if (output.generation != generation_) {
        // The backend answered a request from before a seek/reconfigure.
        ++droppedStaleFrames_;
        return 0;
    }
    if (!output.valid() || !samePlan(output.plan, plan_))
        return fail(-EBADMSG);
    queue_.push_back(std::move(output));
    return 0;
}

int Session::seek() {
    if (state_ != SessionState::Ready || !backend_)
        return -EINVAL;
    const int rc = backend_->flush();
    if (rc != 0)
        return fail(rc);
    ++generation_;
    droppedOnSeekFrames_ += static_cast<uint32_t>(queue_.size());
    queue_.clear();
    ++seekCount_;
    return 0;
}

int Session::reconfigure(const FormatDescription &format) {
    if (state_ != SessionState::Ready || !backend_)
        return -EINVAL;

    const RouteResult route = registry_.route(format);
    lastRouteReason_ = route.reason;
    if (!route.selected) {
        (void)backend_->release();
        backend_.reset();
        queue_.clear();
        ++generation_; // no queued or late output of the old format may surface
        registrationIndex_ = -1;
        format_ = FormatDescription{};
        plan_ = PixelBufferPlan{};
        state_ = SessionState::Faulted;
        fault_ = -ENODEV;
        return -ENODEV;
    }

    const int releaseRc = backend_->release();
    backend_.reset();
    queue_.clear();
    ++generation_;
    if (releaseRc != 0) {
        registrationIndex_ = -1;
        format_ = FormatDescription{};
        plan_ = PixelBufferPlan{};
        state_ = SessionState::Faulted;
        fault_ = releaseRc;
        return releaseRc;
    }

    const int rc = routeAndStart(format);
    if (rc != 0) {
        registrationIndex_ = -1;
        format_ = FormatDescription{};
        plan_ = PixelBufferPlan{};
        state_ = SessionState::Faulted;
        fault_ = rc;
        return rc;
    }
    state_ = SessionState::Ready;
    return 0;
}

bool Session::popFrame(OutputFrame &out) {
    while (!queue_.empty()) {
        OutputFrame frame = std::move(queue_.front());
        queue_.pop_front();
        if (frame.generation != generation_) {
            ++droppedStaleFrames_;
            continue;
        }
        out = std::move(frame);
        ++deliveredFrames_;
        return true;
    }
    return false;
}

int Session::fail(int err) {
    fault_ = err;
    state_ = SessionState::Faulted;
    queue_.clear();
    if (backend_) {
        (void)backend_->release();
        backend_.reset();
    }
    return err;
}

int Session::close() {
    if (state_ == SessionState::Closed)
        return 0;
    int rc = 0;
    if (backend_) {
        rc = backend_->release();
        backend_.reset();
    }
    queue_.clear();
    if (rc != 0) {
        fault_ = rc;
        state_ = SessionState::Faulted;
        return rc;
    }
    state_ = SessionState::Closed;
    return 0;
}

} // namespace vt
} // namespace phx_vcn