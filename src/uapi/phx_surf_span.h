// SPDX-License-Identifier: MIT
// phx_surf_span.h — the ONE rule for the page range selector 23 exports and RADV host-imports.
//
// An IOSurface's visible rows end at pitch*height, but the descriptor that owns them is allocated in whole pages.
// RADV maps the imported buffer at its real render VA, and the kernel refuses a map that names bytes beyond the
// Bo, so the producer must export (and the importer must import) the allocation rounded up to the host-pointer
// import alignment -- never the unaligned visible end. Both the Metal plugin (NVMTLDriver) and the Phase 1
// acceptance probe use this helper, so the two cannot disagree about the length for the same surface.
//
// Failure (nonzero) means the caller must fall back to the copy path: a zero/aligned-impossible alignment, an
// empty surface, a visible range larger than the allocation, or an alignment round-up that overflows.
#ifndef PHX_SURF_SPAN_H
#define PHX_SURF_SPAN_H

#include <stdint.h>

// `visible_bytes` is IOSurfaceGetBytesPerRow(s)*IOSurfaceGetHeight(s) (the pixel-visible row range, including
// row padding); `alloc_bytes` is IOSurfaceGetAllocSize(s); `align` is the host-pointer import alignment (a power
// of two, normally the VM page size). On success `*span_out` is the page-aligned allocation span, which covers
// every visible row and fits the surface's page-rounded memory descriptor.
static inline int phx_surface_export_span(uint64_t visible_bytes, uint64_t alloc_bytes, uint64_t align,
                                          uint64_t *span_out)
{
    if (!span_out)
        return -1;
    *span_out = 0;
    if (!visible_bytes || !alloc_bytes || !align || (align & (align - 1)))
        return -1;
    if (alloc_bytes > UINT64_MAX - (align - 1))
        return -1;
    const uint64_t span = (alloc_bytes + align - 1) & ~(align - 1);
    if (span < visible_bytes)
        return -1;
    *span_out = span;
    return 0;
}

#endif /* PHX_SURF_SPAN_H */
