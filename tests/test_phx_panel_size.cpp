// Host tests for the pure panel-size policy shared by PhxAMDFB (Item #81, Part 1).
// CPU only: no IOKit, no MMIO, no live system files.
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "phx_panel_size.h"

namespace {

// Real 128-byte base EDID of the internal 16" CSOT panel (0x0e6f:0x1615).
const uint8_t kCsotEdid[128] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x0e, 0x6f, 0x15, 0x16, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x1f, 0x01, 0x04, 0xb5, 0x22, 0x16, 0x78, 0x03, 0xbe, 0x60, 0xa3, 0x54, 0x4c, 0x99, 0x26,
    0x0f, 0x51, 0x56, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0xff, 0x6b, 0x00, 0xa0, 0xa0, 0x40, 0x5e, 0x60, 0x30, 0x20,
    0x36, 0x00, 0x58, 0xd7, 0x10, 0x00, 0x00, 0x18, 0xfd, 0xd7, 0x00, 0xa0, 0xa0, 0x40, 0x5e, 0x60,
    0x30, 0x20, 0x36, 0x00, 0x58, 0xd7, 0x10, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x30,
    0x78, 0xcc, 0xcc, 0x38, 0x01, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfe,
    0x00, 0x4d, 0x4e, 0x47, 0x30, 0x30, 0x37, 0x44, 0x41, 0x31, 0x2d, 0x4a, 0x0a, 0x20, 0x00, 0x6a,
};

void fixChecksum(uint8_t edid[128]) {
    uint8_t sum = 0;
    for (int i = 0; i < 127; ++i) sum = static_cast<uint8_t>(sum + edid[i]);
    edid[127] = static_cast<uint8_t>(-sum);
}

void testRealCsotEdidSize() {
    uint16_t width = 0, height = 0;
    assert(phx::decodeEdidPanelSizeMm(kCsotEdid, sizeof(kCsotEdid), 2560, 1600, width, height));
    assert(width == 344);
    assert(height == 215);
    phx::panelsize::Size size{};
    assert(phx::panelsize::fromEdid(kCsotEdid, sizeof(kCsotEdid), 2560, 1600, size));
    assert(size.widthMm == 344 && size.heightMm == 215);
    assert(phx::panelsize::complete(size));
    // Diagonal: sqrt(344^2 + 215^2) = 405.66 mm = 15.97 inches.
    const double diagMm = std::sqrt(344.0 * 344.0 + 215.0 * 215.0);
    const double diagIn = diagMm / 25.4;
    assert(diagMm > 405.6 && diagMm < 405.7);
    assert(diagIn > 15.96 && diagIn < 15.98);
}

void testFallbackAndRejection() {
    // Unknown active raster still falls back to the first DTD's millimetre size.
    uint16_t width = 0, height = 0;
    assert(phx::decodeEdidPanelSizeMm(kCsotEdid, sizeof(kCsotEdid), 1920, 1080, width, height));
    assert(width == 344 && height == 215);

    // Zeroing the DTD millimetre fields falls back to EDID bytes 21/22 in centimetres.
    uint8_t cmOnly[128];
    std::memcpy(cmOnly, kCsotEdid, sizeof(cmOnly));
    for (int slot = 0; slot < 2; ++slot) {
        uint8_t *dtd = cmOnly + 54 + slot * 18;
        dtd[12] = 0;
        dtd[13] = 0;
        dtd[14] &= static_cast<uint8_t>(0x0f);   // clear the upper nibble shared by width/height
    }
    fixChecksum(cmOnly);
    assert(phx::decodeEdidPanelSizeMm(cmOnly, sizeof(cmOnly), 2560, 1600, width, height));
    assert(width == 340 && height == 220);
    phx::panelsize::Size cmSize{};
    assert(phx::panelsize::fromEdid(cmOnly, sizeof(cmOnly), 2560, 1600, cmSize));
    assert(cmSize.widthMm == 340 && cmSize.heightMm == 220);

    // One missing centimetre field is not a complete size.
    uint8_t halfCm[128];
    std::memcpy(halfCm, cmOnly, sizeof(halfCm));
    halfCm[21] = 0;
    fixChecksum(halfCm);
    assert(!phx::decodeEdidPanelSizeMm(halfCm, sizeof(halfCm), 2560, 1600, width, height));

    // Invalid checksum, header, short buffer and null pointer are rejected.
    uint8_t badChecksum[128];
    std::memcpy(badChecksum, kCsotEdid, sizeof(badChecksum));
    badChecksum[127] ^= 0x01;
    assert(!phx::decodeEdidPanelSizeMm(badChecksum, sizeof(badChecksum), 2560, 1600, width, height));
    uint8_t badHeader[128];
    std::memcpy(badHeader, kCsotEdid, sizeof(badHeader));
    badHeader[0] = 0x01;
    fixChecksum(badHeader);
    assert(!phx::decodeEdidPanelSizeMm(badHeader, sizeof(badHeader), 2560, 1600, width, height));
    assert(!phx::decodeEdidPanelSizeMm(kCsotEdid, 127, 2560, 1600, width, height));
    assert(!phx::decodeEdidPanelSizeMm(nullptr, 128, 2560, 1600, width, height));
    phx::panelsize::Size out{};
    assert(!phx::panelsize::fromEdid(badChecksum, sizeof(badChecksum), 2560, 1600, out));
    assert(!phx::panelsize::complete(out));
}

void testLateAttachPredicateAndFill() {
    const phx::panelsize::Size unknown{0, 0};
    const phx::panelsize::Size partial{344, 0};
    const phx::panelsize::Size real{344, 215};
    const phx::panelsize::Size other{344, 216};
    assert(!phx::panelsize::complete(unknown));
    assert(!phx::panelsize::complete(partial));
    assert(phx::panelsize::complete(real));
    assert(phx::panelsize::same(real, real));
    assert(!phx::panelsize::same(real, other));
    // Only the unknown -> known transition while started needs the deferred refresh.
    assert(phx::panelsize::needsLateAttachNotify(true, unknown, real));
    assert(phx::panelsize::needsLateAttachNotify(true, partial, real));
    assert(!phx::panelsize::needsLateAttachNotify(false, unknown, real));
    assert(!phx::panelsize::needsLateAttachNotify(true, real, real));
    assert(!phx::panelsize::needsLateAttachNotify(true, unknown, partial));
    assert(!phx::panelsize::needsLateAttachNotify(true, real, other));

    struct FakeModeInfo {
        uint32_t refreshRate = 0;
        uint32_t imageWidth = 0;
        uint32_t imageHeight = 0;
        uint32_t flags = 0;
    };
    FakeModeInfo info{};
    info.refreshRate = 120 << 16;
    info.flags = 3;
    phx::panelsize::fillImageDimensions(info, real);
    assert(info.imageWidth == 344 && info.imageHeight == 215);
    assert(info.refreshRate == (120u << 16));
    assert(info.flags == 3);

    // A detailed-timing description carries the same fields alongside nominal dimensions.
    struct FakeModeDescription {
        uint32_t nominalWidth = 2880;
        uint32_t nominalHeight = 1800;
        uint32_t imageWidth = 0;
        uint32_t imageHeight = 0;
    };
    FakeModeDescription desc{};
    phx::panelsize::fillImageDimensions(desc, real);
    assert(desc.nominalWidth == 2880 && desc.nominalHeight == 1800);
    assert(desc.imageWidth == 344 && desc.imageHeight == 215);
}

}  // namespace

int main() {
    testRealCsotEdidSize();
    testFallbackAndRejection();
    testLateAttachPredicateAndFill();
    std::printf("test_phx_panel_size: PASS\n");
    return 0;
}
