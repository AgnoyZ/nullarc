#pragma once

// Head-0 CPU scanout copy accounting.
//
// The existing counters cannot prove "zero copies" or "copies resumed":
// debug.nvaccel_iop_src_surf counts IOSurface-sourced frames on both the
// zero-copy flip path and the CPU copy path, debug.nvaccel_iop_ok_h0 counts
// completed head-0 frames of either kind, and debug.nvaccel_iop_flip_home
// counts attempts (including failed ones).  This helper is called only after
// the CPU copy loop has completed a frame, so its result is exactly "head 0
// completed a CPU scanout copy in this window".
//
// It is a template over the atomic add so the kernel can use its normal
// atomic increment while host tests pass a plain accumulator; both exercise
// the same branch.

#include <stdint.h>

namespace phx::iopcopy {

inline constexpr uint32_t kMeasuredHead = 0;

template <typename Add>
inline void noteCompletedCopy(uint32_t head, int64_t us, int64_t *frames, int64_t *usSum, Add add) {
    if (head != kMeasuredHead) return;
    if (us < 0) return;
    add(frames, 1);
    add(usSum, us);
}

}  // namespace phx::iopcopy
