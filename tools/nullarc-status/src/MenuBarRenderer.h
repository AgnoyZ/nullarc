// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
// Retina offscreen CGImage renderer for the ErhaiStatus menu bar item.
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import "Prefs.h"
#import "SystemMetrics.h"

NS_ASSUME_NONNULL_BEGIN

@interface ErhaiMenuBarRenderer : NSObject

// Computes a deduplication key for the current bar state; if unchanged from
// lastSignature (along with appearance and backing scale), callers can skip
// regenerating the menu bar image.
- (NSString *)signatureForPrefs:(ErhaiPrefs)prefs
                            cpu:(ErhaiCpuSample)cpu
                         memory:(ErhaiMemSample)mem
                        network:(ErhaiNetSample)net
                          power:(ErhaiPowerSample)power
                            gpu:(ErhaiGpuSample)gpu;

// Rasterizes the menu bar content directly to a Retina CGImageRef for the given
// NSAppearance and backing scale factor, returning the logical width in points.
- (nullable CGImageRef)createBarCGImageForPrefs:(ErhaiPrefs)prefs
                                            cpu:(ErhaiCpuSample)cpu
                                         memory:(ErhaiMemSample)mem
                                        network:(ErhaiNetSample)net
                                          power:(ErhaiPowerSample)power
                                            gpu:(ErhaiGpuSample)gpu
                                     appearance:(nullable NSAppearance *)appearance
                                          scale:(CGFloat)scale
                                       outWidth:(CGFloat *)outWidth CF_RETURNS_RETAINED;

@end

NS_ASSUME_NONNULL_END
