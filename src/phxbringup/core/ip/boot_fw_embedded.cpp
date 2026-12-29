#include "boot_fw_embedded.h"
#include <string.h>
#if defined(KERNEL) || defined(MACOS_KEXT)
#include <libkern/zlib.h>
#include <libkern/crypto/sha2.h>
#include <IOKit/IOLib.h>
#else
#include <zlib.h>
#include <CommonCrypto/CommonDigest.h>
#include <stdlib.h>
#endif
namespace phx { namespace ip { namespace {
constexpr uint32_t kMaxSliceBytes = 512u * 1024u;
struct ZAlloc { size_t live; size_t peak; };
struct ZHeader { size_t size; };
voidpf boundedAlloc(voidpf opaque, uInt count, uInt size) {
    ZAlloc *state = static_cast<ZAlloc *>(opaque);
    if (!state || !count || !size || count > 65536u / size) return Z_NULL;
    const size_t bytes = static_cast<size_t>(count) * size;
    if (bytes > 65536u - state->live - sizeof(ZHeader)) return Z_NULL;
#ifdef KERNEL
    void *memory = IOMalloc(bytes + sizeof(ZHeader));
#else
    void *memory = malloc(bytes + sizeof(ZHeader));
#endif
    if (!memory) return Z_NULL;
    ZHeader *header = static_cast<ZHeader *>(memory); header->size = bytes + sizeof(ZHeader);
    state->live += header->size; if (state->live > state->peak) state->peak = state->live;
    return header + 1;
}
void boundedFree(voidpf opaque, voidpf memory) {
    if (!memory) return; ZAlloc *state = static_cast<ZAlloc *>(opaque); ZHeader *header = static_cast<ZHeader *>(memory) - 1;
    if (state && state->live >= header->size) state->live -= header->size;
#ifdef KERNEL
    IOFree(header, header->size);
#else
    free(header);
#endif
}
bool equalDigest(const uint8_t *a, const uint8_t *b) { uint8_t diff = 0; for (size_t i = 0; i < 32; ++i) diff |= a[i] ^ b[i]; return diff == 0; }
BootFwResult unpackOne(const BootFwView &view, const BootFwSlice &slice, uint8_t *scratch, BootFwStageFn stage, void *context, size_t *peak) {
    if (slice.slot > 17 || !slice.rawSize || slice.rawSize > kMaxSliceBytes || !slice.zSize || slice.zOffset > view.blobSize || slice.zSize > view.blobSize - slice.zOffset) return BootFwResult::Bounds;
    z_stream stream = {}; ZAlloc alloc = {}; stream.zalloc = boundedAlloc; stream.zfree = boundedFree; stream.opaque = &alloc;
    stream.next_in = const_cast<Bytef *>(view.blob + slice.zOffset); stream.avail_in = slice.zSize;
    stream.next_out = scratch; stream.avail_out = slice.rawSize;
    int status = inflateInit(&stream); if (status != Z_OK) return status == Z_MEM_ERROR ? BootFwResult::Allocation : BootFwResult::Inflate;
    status = inflate(&stream, Z_FINISH); const bool complete = status == Z_STREAM_END && stream.total_out == slice.rawSize && stream.total_in == slice.zSize;
    inflateEnd(&stream); if (alloc.live != 0) return BootFwResult::Allocation; if (peak && alloc.peak > *peak) *peak = alloc.peak;
    if (!complete) return status == Z_STREAM_END ? BootFwResult::Size : BootFwResult::Inflate;
    uint8_t digest[32];
#ifdef KERNEL
    SHA256_CTX sha; SHA256_Init(&sha); SHA256_Update(&sha, scratch, slice.rawSize); SHA256_Final(digest, &sha);
#else
    CC_SHA256(scratch, static_cast<CC_LONG>(slice.rawSize), digest);
#endif
    if (!equalDigest(digest, slice.sha256)) return BootFwResult::Hash;
    return stage(context, slice.slot, scratch, slice.rawSize) ? BootFwResult::Ok : BootFwResult::Stage;
}
}
bool phx_boot_fw_view(BootFwView *view) {
    if (!view) return false; *view = BootFwView{};
#ifdef PHX_BOOT_FW_HEADER_INCLUDED
    view->slices = reinterpret_cast<const BootFwSlice *>(kPhxBootFwSlices); view->blob = kPhxBootFwBlob; view->blobSize = kPhxBootFwBlobSize; view->count = PHX_BOOT_FW_SLICE_COUNT; view->available = true; return true;
#else
    return true;
#endif
}
BootFwResult phx_boot_fw_unpack(const BootFwView &view, BootFwStageFn stage, void *context, size_t *peakScratch) {
    if (peakScratch) *peakScratch = 0; if (!view.available) return BootFwResult::Invalid;
    if (!view.slices || !view.blob || view.count != 18 || !stage) return BootFwResult::Invalid;
    size_t maxRaw = 0; for (uint32_t i = 0; i < view.count; ++i) { if (view.slices[i].rawSize > kMaxSliceBytes) return BootFwResult::Bounds; if (view.slices[i].rawSize > maxRaw) maxRaw = view.slices[i].rawSize; }
    if (peakScratch) *peakScratch = maxRaw;
#if defined(KERNEL) || defined(MACOS_KEXT)
    uint8_t *scratch = static_cast<uint8_t *>(IOMalloc(maxRaw));
#else
    uint8_t *scratch = static_cast<uint8_t *>(malloc(maxRaw));
#endif
    if (!scratch) return BootFwResult::Allocation; BootFwResult result = BootFwResult::Ok;
    for (uint32_t i = 0; i < view.count; ++i) { result = unpackOne(view, view.slices[i], scratch, stage, context, peakScratch); if (result != BootFwResult::Ok) break; }
#if defined(KERNEL) || defined(MACOS_KEXT)
    IOFree(scratch, maxRaw);
#else
    free(scratch);
#endif
    return result;
}
}}
