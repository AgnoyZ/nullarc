// ws_anim_scaled — the e856 stage-2 workload: the SAME fixed e754 panel, plus a continuously moving marker
// OUTSIDE the frozen ROI, plus a monotonic frame receipt.
//
// Why the window shape changed (offline rationale, not a live claim):
//   The old shape was ONE full-screen OPAQUE borderless window. macOS can promote such a window to direct
//   scan-out and bypass WindowServer's Metal compositor, so during the measured A2 window WindowServer never
//   rendered into a share-bound display IOSurface and the plugin recorded outcome=no-share-target targets=0
//   until the window was torn down.  This workload instead keeps the full-panel e754 pattern in a NON-OPAQUE
//   (composited) base window and adds a smaller, genuinely non-full-screen TRANSLUCENT animated overlay window
//   on top of it.  A non-opaque base plus an overlapping translucent window cannot be direct-scanned, so
//   WindowServer must GPU-composite both into its display IOSurface every frame for the whole A2 -> B -> C run.
//
//   The overlay is placed in a frozen-check-safe rectangle (right of the ROI, between the y=200 and y=1300 bar
//   sample rows, above the y=1430..1510 marker band), so phx_e754_pattern, roi_probe and the ROI imgdiff still
//   see the identical e754 panel.  Exactly two fixed windows and their backing stores exist for the whole run;
//   nothing creates a new IOSurface per frame, so the 64-entry kernel share table is not churned.
//
//   Every ACTUAL draw (not every timer tick) appends one line to the receipt named by PHX_ANIM_RECEIPT:
//
//       PHX-FRAME frame=<n> mono_ns=<CLOCK_MONOTONIC> x=<marker origin> pid=<pid>
//
//   The runbook slices these by CLOCK_MONOTONIC window bounds.  A timer that fires but whose view is not drawn
//   writes nothing, so "frames" here means real draws, never timer ticks.  The driver's own counters and the
//   WindowServer publish sequence are still the authority for a completed frame; this receipt only proves the
//   workload asked for a changing frame at that monotonic instant.
//
// This file is compiled and inspected offline.  The live leg is NOT run by this task; that is a hardware gap.
//
// usage: ws_anim_scaled [seconds] [--receipt PATH] [--fps N]
//   env: PHX_ANIM_RECEIPT overrides --receipt; PHX_ANIM_FPS seeds --fps; NVMTL_PHX_SURFSHARE=0 is set by the
//        runbook so this process can never export a shared surface of its own.
//
#import <Cocoa/Cocoa.h>

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint64_t mono_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

@interface AnimView : NSView
@property (nonatomic) CGFloat scale;
@property (nonatomic) double phase;      // 0..1 marker sweep position
@property (nonatomic) uint64_t drawCount;
@property (nonatomic, assign) int receiptFD;
@end

@implementation AnimView

// ROI in image pixels, origin top-left of the 2560x1600 capture (unchanged from the e754 still).
static const NSRect kROIPixels = { {1024, 544}, {512, 512} };
// Dynamic marker band: image pixels, fully outside the ROI and away from the bar sample rows.
static const NSRect kMarkerBand = { {0, 1430}, {2560, 80} };
static const CGFloat kMarkerW = 240.0;
// Translucent overlay: image pixels.  Right of the ROI (x >= 1536), between the y=200 and y=1300 bar sample
// rows, and above the marker band.  It is screen-fraction independent because it is derived from the window size.
static const NSRect kOverlayPixels = { {1800, 700}, {500, 400} };

- (BOOL)isFlipped { return YES; }

- (void)drawRect:(NSRect)dirty
{
    (void)dirty;
    NSRect b = self.bounds;
    CGFloat s = self.scale > 0 ? self.scale : 1.0;
    NSRect roi = NSMakeRect(kROIPixels.origin.x / s, kROIPixels.origin.y / s,
                            kROIPixels.size.width / s, kROIPixels.size.height / s);

    [[NSColor blackColor] setFill];
    NSRectFill(b);

    // Eight vertical bars across the full screen: the frozen e754 sRGB values.
    CGFloat w = b.size.width / 8.0;
    for (int i = 0; i < 8; i++) {
        NSColor *c = [NSColor colorWithSRGBRed:(i & 1) ? 0.95 : 0.10
                                         green:(i & 2) ? 0.90 : 0.15
                                          blue:(i & 4) ? 0.85 : 0.20
                                         alpha:1.0];
        [[c colorUsingColorSpace:[NSColorSpace sRGBColorSpace]] setFill];
        NSRectFill(NSMakeRect(i * w, 0, w, b.size.height));
    }

    // 16-image-pixel checkerboard inside the fixed ROI (bit-identical on every draw).
    CGFloat cell = 16.0 / s;
    int nx = (int)lround(roi.size.width / cell);
    int ny = (int)lround(roi.size.height / cell);
    for (int y = 0; y < ny; y++) {
        for (int x = 0; x < nx; x++) {
            BOOL on = ((x + y) & 1) != 0;
            [[NSColor colorWithSRGBRed:on ? 1.0 : 0.0
                                 green:on ? 1.0 : 0.0
                                  blue:on ? 1.0 : 0.0
                                 alpha:1.0] setFill];
            NSRectFill(NSMakeRect(roi.origin.x + x * cell, roi.origin.y + y * cell, cell, cell));
        }
    }

    // 8-image-pixel marker border around the ROI: red top, green right, blue bottom, white left.
    CGFloat m = 8.0 / s;
    [[NSColor colorWithSRGBRed:1 green:0 blue:0 alpha:1] setFill];
    NSRectFill(NSMakeRect(roi.origin.x, roi.origin.y, roi.size.width, m));
    [[NSColor colorWithSRGBRed:0 green:1 blue:0 alpha:1] setFill];
    NSRectFill(NSMakeRect(NSMaxX(roi) - m, roi.origin.y, m, roi.size.height));
    [[NSColor colorWithSRGBRed:0 green:0 blue:1 alpha:1] setFill];
    NSRectFill(NSMakeRect(roi.origin.x, NSMaxY(roi) - m, roi.size.width, m));
    [[NSColor colorWithSRGBRed:1 green:1 blue:1 alpha:1] setFill];
    NSRectFill(NSMakeRect(roi.origin.x, roi.origin.y, m, roi.size.height));

    // The only changing pixels: a magenta band that sweeps left->right outside the ROI.  It never overlaps the
    // ROI or the phx_e754_pattern bar samples, so both screenshots still decode as the frozen pattern.
    const CGFloat bandX = kMarkerBand.origin.x / s;
    const CGFloat bandY = kMarkerBand.origin.y / s;
    const CGFloat bandW = kMarkerBand.size.width / s;
    const CGFloat bandH = kMarkerBand.size.height / s;
    const CGFloat markerW = kMarkerW / s;
    const CGFloat travel = bandW - markerW;
    const CGFloat mx = bandX + (CGFloat)(self.phase * travel);
    [[NSColor colorWithSRGBRed:1.0 green:0.0 blue:1.0 alpha:1.0] setFill];
    NSRectFill(NSMakeRect(mx, bandY, markerW, bandH));

    // Count only actual draws, and only after the pixels were produced.  A timer tick with no draw writes
    // nothing, so this receipt can never be inflated by the timer.
    self.drawCount += 1;
    if (self.receiptFD >= 0) {
        char line[256];
        int n = snprintf(line, sizeof line, "PHX-FRAME frame=%llu mono_ns=%llu x=%d pid=%d\n",
                         (unsigned long long)self.drawCount, (unsigned long long)mono_ns(),
                         (int)(mx * s), (int)getpid());
        if (n > 0 && (size_t)n < sizeof line) {
            ssize_t ignored = write(self.receiptFD, line, (size_t)n);
            (void)ignored;
        }
    }
}

@end

// The translucent overlay.  Its window is NOT full-screen and has alphaValue < 1, so WindowServer must blend it
// with the full-panel base window every time either changes.  That keeps the Metal composite pass live through the
// whole measured run.  The view itself draws opaque colours; the window's alphaValue provides the translucency.
@interface OverlayView : NSView
@property (nonatomic) double phase;      // 0..1 sweep position inside the overlay
@end

@implementation OverlayView

- (BOOL)isFlipped { return YES; }
- (BOOL)isOpaque { return NO; }

- (void)drawRect:(NSRect)dirty
{
    (void)dirty;
    NSRect b = self.bounds;
    // A translucent-looking panel: dark teal fill plus a bright bar that sweeps inside the overlay.  The window's
    // alphaValue (0.5) halves every pixel when WindowServer composites it over the base window.
    [[NSColor colorWithSRGBRed:0.02 green:0.20 blue:0.22 alpha:1.0] setFill];
    NSRectFill(b);
    CGFloat barW = b.size.width * 0.18;
    CGFloat travel = b.size.width - barW;
    CGFloat x = (CGFloat)(self.phase * travel);
    [[NSColor colorWithSRGBRed:1.0 green:0.85 blue:0.10 alpha:1.0] setFill];
    NSRectFill(NSMakeRect(x, 0, barW, b.size.height));
}

@end

int main(int argc, char **argv)
{
    @autoreleasepool {
        double secs = 60.0;
        double fps = 30.0;
        const char *fpsenv = getenv("PHX_ANIM_FPS");
        if (fpsenv && *fpsenv) fps = atof(fpsenv);
        const char *receipt = getenv("PHX_ANIM_RECEIPT");
        if (argc > 1 && argv[1][0] != '-') secs = atof(argv[1]);
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--receipt") && i + 1 < argc) receipt = argv[++i];
            else if (!strcmp(argv[i], "--fps") && i + 1 < argc) fps = atof(argv[++i]);
        }
        if (fps <= 0 || fps > 240) fps = 30.0;

        int fd = -1;
        if (receipt && *receipt) {
            fd = open(receipt, O_WRONLY | O_CREAT | O_APPEND, 0644);
        }
        if (fd >= 0) {
            char line[160];
            int n = snprintf(line, sizeof line, "PHX-ANIM start mono_ns=%llu pid=%d fps=%.1f\n",
                             (unsigned long long)mono_ns(), (int)getpid(), fps);
            if (n > 0) { ssize_t ignored = write(fd, line, (size_t)n); (void)ignored; }
        }

        NSScreen *screen = [NSScreen mainScreen];
        NSRect frame = [screen frame];
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        NSWindow *w = [[NSWindow alloc] initWithContentRect:frame
                                                  styleMask:NSWindowStyleMaskBorderless
                                                    backing:NSBackingStoreBuffered
                                                      defer:NO
                                                     screen:screen];
        w.backgroundColor = [NSColor clearColor];
        // NON-OPAQUE on purpose: an opaque full-panel window can be promoted to direct scan-out, which bypasses
        // WindowServer's Metal compositor and leaves no selector-23 target.  A non-opaque base window must be
        // composited, and the translucent overlay below keeps that composite pass live on every frame.
        w.opaque = NO;
        w.hasShadow = NO;
        w.level = NSFloatingWindowLevel;
        w.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                               NSWindowCollectionBehaviorStationary |
                               NSWindowCollectionBehaviorIgnoresCycle;
        w.ignoresMouseEvents = YES;
        AnimView *v = [[AnimView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
        v.scale = w.backingScaleFactor;
        v.receiptFD = fd;
        v.phase = 0.0;
        v.drawCount = 0;
        w.contentView = v;
        [w makeKeyAndOrderFront:nil];

        // Second, genuinely non-full-screen window: a translucent animated overlay over the base panel.  It sits
        // above the base window and overlaps it, so WindowServer cannot promote either window to scan-out and must
        // GPU-composite them together into its display IOSurface.  Screen coordinates are points; the frozen
        // pixel rectangles are converted by the same capture-to-point scale the base view uses.
        const CGFloat sx = frame.size.width / 2560.0;
        const CGFloat sy = frame.size.height / 1600.0;
        NSRect oframe = NSMakeRect(frame.origin.x + kOverlayPixels.origin.x * sx,
                                   frame.origin.y + frame.size.height -
                                       (kOverlayPixels.origin.y + kOverlayPixels.size.height) * sy,
                                   kOverlayPixels.size.width * sx,
                                   kOverlayPixels.size.height * sy);
        NSWindow *ow = [[NSWindow alloc] initWithContentRect:oframe
                                                   styleMask:NSWindowStyleMaskBorderless
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO
                                                      screen:screen];
        ow.backgroundColor = [NSColor clearColor];
        ow.opaque = NO;
        ow.alphaValue = 0.5;
        ow.hasShadow = NO;
        ow.level = NSFloatingWindowLevel + 1;
        ow.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                NSWindowCollectionBehaviorStationary |
                                NSWindowCollectionBehaviorIgnoresCycle;
        ow.ignoresMouseEvents = YES;
        OverlayView *ov = [[OverlayView alloc] initWithFrame:NSMakeRect(0, 0, oframe.size.width, oframe.size.height)];
        ov.phase = 0.0;
        ow.contentView = ov;
        [ow orderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
        printf("ws_anim_scaled pid=%d win=%ld frame=%.0f,%.0f,%.0f,%.0f scale=%.2f "
               "roi_px=%.0f,%.0f,%.0f,%.0f marker_band=%.0f,%.0f,%.0f,%.0f "
               "overlay_px=%.0f,%.0f,%.0f,%.0f overlay_win=%ld alpha=0.50 receipt=%s\n",
               getpid(), (long)[w windowNumber], frame.origin.x, frame.origin.y,
               frame.size.width, frame.size.height, (double)w.backingScaleFactor,
               kROIPixels.origin.x, kROIPixels.origin.y, kROIPixels.size.width, kROIPixels.size.height,
               kMarkerBand.origin.x, kMarkerBand.origin.y, kMarkerBand.size.width, kMarkerBand.size.height,
               kOverlayPixels.origin.x, kOverlayPixels.origin.y, kOverlayPixels.size.width, kOverlayPixels.size.height,
               (long)[ow windowNumber], receipt ? receipt : "(none)");
        fflush(stdout);

        // Force one full draw immediately so a very short run still has a frame.
        [v setNeedsDisplay:YES];

        const NSTimeInterval tick = 1.0 / fps;
        __block uint64_t ticks = 0;
        NSTimer *t = [NSTimer scheduledTimerWithTimeInterval:tick repeats:YES block:^(NSTimer *timer) {
            (void)timer;
            ticks++;
            // Triangle sweep so every tick changes the marker position deterministically.
            const uint64_t period = 120;
            uint64_t half = ticks % period;
            double p = (half <= period / 2) ? (double)half / (period / 2.0)
                                            : 2.0 - (double)half / (period / 2.0);
            v.phase = p;
            [v setNeedsDisplay:YES];
            // The overlay sweeps on its own, shorter period so both windows change every tick.  Its invalidation
            // is what forces WindowServer to composite the translucent window over the base on every frame.
            ov.phase = (double)(ticks % 90) / 90.0;
            [ov setNeedsDisplay:YES];
        }];
        (void)t;
        [NSTimer scheduledTimerWithTimeInterval:secs repeats:NO block:^(NSTimer *timer) {
            (void)timer;
            [NSApp terminate:nil];
        }];
        [NSApp run];

        [ow close];

        if (fd >= 0) {
            char line[160];
            int n = snprintf(line, sizeof line, "PHX-ANIM end frames=%llu mono_ns=%llu pid=%d\n",
                             (unsigned long long)v.drawCount, (unsigned long long)mono_ns(), (int)getpid());
            if (n > 0) { ssize_t ignored = write(fd, line, (size_t)n); (void)ignored; }
            close(fd);
        }
    }
    return 0;
}
