#include "../../src/phxbringup/core/ip/boot_fw_embedded.h"
#include <cassert>
#include <cstdint>
#include <vector>

namespace {
struct Capture { uint32_t calls = 0; uint32_t expected[18]{}; };
bool stage(void *opaque, uint32_t slot, const uint8_t *bytes, uint32_t size) {
    Capture *capture = static_cast<Capture *>(opaque);
    assert(slot == capture->calls);
    assert(size > 0);
    for (uint32_t i = 0; i < size; ++i) assert(bytes[i] == capture->expected[slot]);
    ++capture->calls;
    return true;
}
Capture expectedCapture() {
    Capture result;
    const uint32_t fileIndex[18] = {0,1,2,3,4,4,5,5,6,6,7,7,8,8,8,8,8,8};
    for (uint32_t slot = 0; slot < 18; ++slot) result.expected[slot] = 0x10 + fileIndex[slot];
    return result;
}
}
int main() {
    phx::ip::BootFwView view{};
    assert(phx::ip::phx_boot_fw_view(&view));
#ifdef PHX_BOOT_FW_HEADER_INCLUDED
    assert(view.available && view.count == 18);
    Capture positive = expectedCapture();
    size_t peak = 0;
    assert(phx::ip::phx_boot_fw_unpack(view, stage, &positive, &peak) == phx::ip::BootFwResult::Ok);
    assert(positive.calls == 18);
    assert(peak <= 268160);
    for (int kind = 0; kind < 6; ++kind) {
        std::vector<phx::ip::BootFwSlice> slices(view.slices, view.slices + view.count);
        std::vector<uint8_t> blob(view.blob, view.blob + view.blobSize);
        phx::ip::BootFwView bad = view; bad.slices = slices.data(); bad.blob = blob.data();
        Capture failed = expectedCapture();
        if (kind == 0) blob[slices[0].zOffset + 1] ^= 0xff;
        if (kind == 1) slices[0].zSize -= 2;
        if (kind == 2) {
            const size_t end = slices[0].zOffset + slices[0].zSize;
            blob.insert(blob.begin() + end, 0x7f); ++bad.blobSize; ++slices[0].zSize;
        }
        if (kind == 3) --slices[0].rawSize;
        if (kind == 4) slices[0].zOffset = static_cast<uint32_t>(bad.blobSize);
        if (kind == 5) slices[0].sha256[0] ^= 1;
        size_t failPeak = 0;
        assert(phx::ip::phx_boot_fw_unpack(bad, stage, &failed, &failPeak) != phx::ip::BootFwResult::Ok);
        assert(failed.calls == 0);
        assert(failPeak <= 268160);
    }
#else
    assert(!view.available);
    Capture stub = expectedCapture();
    assert(phx::ip::phx_boot_fw_unpack(view, stage, &stub, nullptr) == phx::ip::BootFwResult::Invalid);
    assert(stub.calls == 0);
#endif
    return 0;
}
