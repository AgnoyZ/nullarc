/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#pragma once

#define NVRM_VRAM_ABI_VERSION 2u
#define NVRM_VRAM_FN_ALLOC    "nvAllocVram"
#define NVRM_VRAM_FN_FREE     "nvFreeVram"

#define NVRM_VRAM_FN_SCANOUT  "nvScanoutInfo"

/* v2 adds the display head (and a reserved plane) so the latch-confirmed Presented report can name the exact
 * (surface, plane, head) that latched. v3 adds the version the DISPLAY TRANSACTION selected: the display pipe
 * entry resolves the exact IOSurface object it was handed (performTransaction's plane 0) into (seq, backingRef)
 * once, before programming, and hands that to the flip. The zcFlip path must use these numbers instead of asking
 * for the newest composited version later -- a newer compositor commit between transaction and flip must not be
 * recorded as the frame this transaction latched. A v1/v2 caller is refused for the zc path: it carries no
 * transaction evidence. */
#define PHX_FB_ABI_ZEROCOPY_VERSION 3u
#define PHX_FB_FN_ZEROCOPY_FLIP     "phxZeroCopyFlip"
#define PHX_FB_FN_ZEROCOPY_HOME     "phxZeroCopyHome"

#define NVRM_VRAM_BAR1_BUDGET (192ull * 1024ull * 1024ull)

struct NVRMVramRequest {
    unsigned int       version;
    unsigned int       flags;
    unsigned long long size;
    unsigned long long actualSize;
    unsigned long long phys;
    void              *kva;
    void              *handle;
    unsigned long long mappedTotal;
    unsigned int width, height, pitch;
    unsigned long long allocationCookie;
    /* Item #47: the depth the framebuffer is scanning the aperture with (8 or 10 bits per
     * component). The CPU-copy fallback must match it: narrow l10r for 8, preserve/expand for 10.
     * Zero on paths that do not fill it is read as 8 (the origin/main behaviour). */
    unsigned int       bitsPerComponent;
};

struct PhxZeroCopyFlipRequest {
    unsigned int version;
    unsigned int flags;
    unsigned int surfaceID;
    unsigned int pixelFormat;
    unsigned int width;
    unsigned int height;
    unsigned int pitch;
    int status;
    void *surface;
    void *memoryDescriptor;
    unsigned int head;    /* v2: the DCN head whose HUBP the flip programs */
    unsigned int plane;   /* v2: reserved, must be 0 */
    /* v3: resolved ONCE at the display-transaction entry that selected this IOSurface. presentValid == 0 means
     * the transaction carried no composited version (the flip still runs; it reports no Presented evidence). */
    unsigned int presentValid;
    unsigned int presentBackingRef;
    unsigned long long presentSeq;
    /* out (filled by zcFlip): the shared-backing lease the display pinned, 0 when none was taken. */
    unsigned long long backingLease;
};
