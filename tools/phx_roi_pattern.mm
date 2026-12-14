// phx_roi_pattern: prove a captured ROI actually carries a target pattern, not just two identical blank images.
// The paired imgdiff check only says A==B; two black frames are identical too.  This tool refuses a missing,
// empty, undecodable or flat ROI, so a failed capture or an absent workload cannot pass as pixel evidence.
//
//   phx_roi_pattern A.png [x y w h]
//   exit 0 PATTERN_OK      exit 1 PATTERN_FLAT      exit 2 cannot load/decode
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { unsigned char *p; size_t w, h, stride; } Img;

static int load(const char *path, Img *im) {
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    if (!url) return 0;
    CGImageSourceRef src = CGImageSourceCreateWithURL(url, NULL);
    CFRelease(url);
    if (!src) return 0;
    CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
    CFRelease(src);
    if (!img) return 0;
    im->w = CGImageGetWidth(img);
    im->h = CGImageGetHeight(img);
    im->stride = im->w * 4;
    im->p = (unsigned char *)calloc(im->h, im->stride);
    if (!im->p) { CGImageRelease(img); return 0; }
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(im->p, im->w, im->h, 8, im->stride, cs,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cs);
    if (!ctx) { free(im->p); im->p = NULL; CGImageRelease(img); return 0; }
    CGContextDrawImage(ctx, CGRectMake(0, 0, im->w, im->h), img);
    CGContextRelease(ctx);
    CGImageRelease(img);
    return 1;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 2 && argc != 6) {
            fprintf(stderr, "usage: %s A.png [x y w h]\n", argv[0]);
            return 2;
        }
        Img a = {};
        if (!load(argv[1], &a)) {
            printf("PATTERN_MISSING load failed: %s\n", argv[1]);
            return 2;
        }
        long x0 = 0, y0 = 0, x1 = (long)a.w, y1 = (long)a.h;
        if (argc == 6) {
            x0 = atol(argv[2]); y0 = atol(argv[3]);
            x1 = x0 + atol(argv[4]); y1 = y0 + atol(argv[5]);
        }
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > (long)a.w) x1 = (long)a.w;
        if (y1 > (long)a.h) y1 = (long)a.h;
        if (x1 <= x0 || y1 <= y0) {
            printf("PATTERN_FLAT empty ROI (image %zux%zu)\n", a.w, a.h);
            free(a.p);
            return 1;
        }
        unsigned char seen[32768];
        memset(seen, 0, sizeof seen);
        unsigned distinct = 0;
        int minv = 255, maxv = 0;
        const unsigned char *ref = a.p + y0 * a.stride + x0 * 4;
        unsigned long long total = 0, differ = 0;
        for (long y = y0; y < y1; ++y) {
            const unsigned char *row = a.p + y * a.stride + x0 * 4;
            for (long x = x0; x < x1; ++x, row += 4) {
                const int r = row[0], g = row[1], b = row[2];
                const int key = ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3);
                if (!seen[key]) { seen[key] = 1; ++distinct; }
                const int luma = (r * 2 + g * 3 + b) / 6;
                if (luma < minv) minv = luma;
                if (luma > maxv) maxv = luma;
                int d = abs(r - ref[0]) + abs(g - ref[1]) + abs(b - ref[2]);
                if (d > 24) ++differ;
                ++total;
            }
        }
        const int range = maxv - minv;
        const double fraction = total ? (double)differ / (double)total : 0.0;
        if (distinct >= 16 && range >= 32 && fraction >= 0.02) {
            printf("PATTERN_OK distinct=%u range=%d differ=%.3f roi=%ld,%ld %ldx%ld image=%zux%zu\n",
                   distinct, range, fraction, x0, y0, x1 - x0, y1 - y0, a.w, a.h);
            free(a.p);
            return 0;
        }
        printf("PATTERN_FLAT distinct=%u range=%d differ=%.3f (need >=16 distinct, >=32 range, >=2%% differ) "
               "roi=%ld,%ld %ldx%ld image=%zux%zu\n",
               distinct, range, fraction, x0, y0, x1 - x0, y1 - y0, a.w, a.h);
        free(a.p);
        return 1;
    }
}
