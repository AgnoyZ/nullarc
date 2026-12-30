#pragma once
#include <stddef.h>
#include <stdint.h>
namespace phx { namespace ip {
enum class BootFwResult : uint8_t { Ok, Invalid, Bounds, Allocation, Inflate, Size, Hash, Stage };
struct BootFwSlice { uint32_t slot, ucodeId, rawSize, zSize, zOffset; uint8_t sha256[32]; };
struct BootFwView { const BootFwSlice *slices; const uint8_t *blob; size_t blobSize; uint32_t count; bool available; };
using BootFwStageFn = bool (*)(void *, uint32_t slot, const uint8_t *, uint32_t size);
bool phx_boot_fw_view(BootFwView *view);
BootFwResult phx_boot_fw_unpack(const BootFwView &view, BootFwStageFn stage, void *context, size_t *peakScratch);
}}
