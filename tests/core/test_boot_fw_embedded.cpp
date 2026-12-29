#include "../../src/phxbringup/core/ip/boot_fw_embedded.h"
#include <cassert>
#include <cstdint>
#include <cstring>
#include <zlib.h>
#include <CommonCrypto/CommonDigest.h>
#include <vector>

namespace {
struct Capture { uint32_t calls = 0; uint32_t failSlot = UINT32_MAX; uint32_t expected[18]{}; };
bool stage(void *opaque, uint32_t slot, const uint8_t *bytes, uint32_t size) {
    Capture *capture = static_cast<Capture *>(opaque);
    assert(slot == capture->calls);
    assert(size > 0);
    for (uint32_t i = 0; i < size; ++i) assert(bytes[i] == capture->expected[slot]);
    ++capture->calls;
    return slot != capture->failSlot;
}
void hashSlice(phx::ip::BootFwSlice &slice, uint8_t value) {
    std::vector<uint8_t> raw(slice.rawSize, value);
    CC_SHA256(raw.data(), static_cast<CC_LONG>(raw.size()), slice.sha256);
}
Capture fixtureCapture() {
    Capture result;
    const uint32_t values[18] = {0x10,0x11,0x12,0x13,0x14,0x14,0x15,0x15,0x16,0x16,0x17,0x17,0x18,0x18,0x18,0x18,0x18,0x18};
    for (uint32_t i = 0; i < 18; ++i) result.expected[i] = values[i];
    return result;
}
}
int main() {
    phx::ip::BootFwView view{};
    assert(phx::ip::phx_boot_fw_view(&view));
#ifdef PHX_BOOT_FW_HEADER_INCLUDED
    assert(view.available && view.count == 18);
    std::vector<phx::ip::BootFwSlice> fixedSlices(view.slices, view.slices + view.count);
    std::vector<uint8_t> fixedBlob;
    const uint8_t values[18] = {0x10,0x11,0x12,0x13,0x14,0x14,0x15,0x15,0x16,0x16,0x17,0x17,0x18,0x18,0x18,0x18,0x18,0x18};
    for (uint32_t i = 0; i < 18; ++i) {
        std::vector<uint8_t> raw(fixedSlices[i].rawSize, values[i]);
        uLongf bound = compressBound(raw.size()); std::vector<uint8_t> compressed(bound);
        assert(compress2(compressed.data(), &bound, raw.data(), raw.size(), 9) == Z_OK); compressed.resize(bound);
        fixedSlices[i].zOffset = static_cast<uint32_t>(fixedBlob.size()); fixedSlices[i].zSize = static_cast<uint32_t>(compressed.size());
        hashSlice(fixedSlices[i], values[i]); fixedBlob.insert(fixedBlob.end(), compressed.begin(), compressed.end());
    }
    view.slices = fixedSlices.data(); view.blob = fixedBlob.data(); view.blobSize = fixedBlob.size();
    Capture positive = fixtureCapture();
    size_t peak = 0;
    assert(phx::ip::phx_boot_fw_unpack(view, stage, &positive, &peak) == phx::ip::BootFwResult::Ok);
    assert(positive.calls == 18);
    assert(peak <= 268160);

    for (int kind = 0; kind < 6; ++kind) {
        std::vector<phx::ip::BootFwSlice> slices(view.slices, view.slices + view.count);
        std::vector<uint8_t> blob(view.blob, view.blob + view.blobSize);
        phx::ip::BootFwView bad = view; bad.slices = slices.data(); bad.blob = blob.data();
        Capture failed = fixtureCapture();
        if (kind == 0) blob[slices[0].zOffset + 1] ^= 0xff;
        if (kind == 1) slices[0].zSize -= 2;
        if (kind == 2) { blob.insert(blob.begin() + slices[0].zOffset + slices[0].zSize, 0x7f); ++bad.blobSize; ++slices[0].zSize; }
        if (kind == 3) { slices[0].rawSize -= 1; std::vector<uint8_t> raw(slices[0].rawSize, 0x10); uLongf compressedSize = compressBound(raw.size()); std::vector<uint8_t> compressed(compressedSize); assert(compress2(compressed.data(), &compressedSize, raw.data(), raw.size(), 9) == Z_OK); compressed.resize(compressedSize); blob.assign(compressed.begin(), compressed.end()); bad.blobSize = blob.size(); slices[0].zOffset = 0; slices[0].zSize = static_cast<uint32_t>(blob.size()); hashSlice(slices[0], 0x10); }
        if (kind == 4) { slices[0].zOffset = static_cast<uint32_t>(bad.blobSize); slices[0].zSize = 4; }
        if (kind == 5) slices[0].sha256[0] ^= 1;
        size_t failPeak = 0;
        assert(phx::ip::phx_boot_fw_unpack(bad, stage, &failed, &failPeak) != phx::ip::BootFwResult::Ok);
        assert(failed.calls <= 18);
        assert(failed.calls == 0 || (kind == 3 && failed.calls == 1));
        assert(failPeak <= 268160);
    }
    Capture callbackFailure = fixtureCapture(); callbackFailure.failSlot = 0;
    assert(phx::ip::phx_boot_fw_unpack(view, stage, &callbackFailure, nullptr) == phx::ip::BootFwResult::Stage);
    assert(callbackFailure.calls == 1);
#else
    assert(!view.available);
#endif
    return 0;
}
