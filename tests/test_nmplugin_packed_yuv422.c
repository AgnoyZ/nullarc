/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * CPU-only Item #37 fixtures for packed YCbCr 4:2:2.
 *
 * The fixtures are deterministic: 75% BT.601 colour bars, both packed chroma
 * orders, a sequence of consecutive frames laid out at per-frame plane
 * offsets, and IOSurface update/plane arithmetic for a padded row. Nothing
 * here opens a Metal device, a Vulkan device or the GPU.
 *
 * The support fixture (tests/fixtures/packed_yuv422_support.tsv) holds
 * synthetic VkFormatFeatureFlags and the answer the contract must give. The
 * live 780M measurement is the all-zero row: RADV reports no 4:2:2 image
 * features there, so a direct VkImage mapping is not usable yet.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvmtl_packed_yuv422.h"

#define FRAMES 8u
#define BARS 8u

/* 75% BT.601 limited-range bars, 8 bits:
 *   Y' = 16 + 219 * (0.299R + 0.587G + 0.114B)
 *   Cb = 128 + 224 * (-0.168736R - 0.331264G + 0.5B)
 *   Cr = 128 + 224 * (0.5R - 0.418688G - 0.081312B)
 * with R, G, B in {0, 0.75} and rounding to the nearest integer. */
typedef struct { uint8_t y, cb, cr; } ycbcr_t;

static const ycbcr_t k_bars[BARS] = {
    { 180, 128, 128 }, /* 75% white   */
    { 162,  44, 142 }, /* 75% yellow  */
    { 131, 156,  44 }, /* 75% cyan    */
    { 112,  72,  58 }, /* 75% green   */
    {  84, 184, 198 }, /* 75% magenta */
    {  65, 100, 212 }, /* 75% red     */
    {  35, 212, 114 }, /* 75% blue    */
    {  16, 128, 128 }, /* black       */
};

static uint64_t fnv1a(uint64_t h, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

static void require(int cond, const char *what)
{
    if (!cond) {
        fprintf(stderr, "FAIL %s\n", what);
        exit(1);
    }
}

/* ---- format table and codec ------------------------------------------- */

static void test_format_table(void)
{
    const nvmtl_packed422_format *g = nvmtl_packed422_for_mtl(NVMTL_PACKED422_MTL_GBGR422);
    const nvmtl_packed422_format *u = nvmtl_packed422_for_mtl(NVMTL_PACKED422_MTL_BGRG422);
    require(g && u, "both Metal formats are described");
    require(g == nvmtl_packed422_for_vk(NVMTL_PACKED422_VK_GBGR422), "GBGR422 maps both ways");
    require(u == nvmtl_packed422_for_vk(NVMTL_PACKED422_VK_BGRG422), "BGRG422 maps both ways");
    require(!nvmtl_packed422_for_mtl(239) && !nvmtl_packed422_for_mtl(242), "neighbours are not 422");

    require(g->vk_format == 1000156000u, "GBGR422 -> VK_FORMAT_G8B8G8R8_422_UNORM");
    require(u->vk_format == 1000156001u, "BGRG422 -> VK_FORMAT_B8G8R8G8_422_UNORM");
    require(g->bytes_per_pixel == 2 && u->bytes_per_pixel == 2, "16 bits per pixel");
    require(g->pixels_per_element == 2 && u->pixels_per_element == 2, "two pixels per element");
    require(g->bytes_per_element == 4 && u->bytes_per_element == 4, "element is 4 bytes (not 2)");
    require(g->luma_byte[0] == 0 && g->luma_byte[1] == 2, "YUY2 luma lanes 0 and 2");
    require(u->luma_byte[0] == 1 && u->luma_byte[1] == 3, "UYVY luma lanes 1 and 3");
}

static void test_chroma_order(void)
{
    const nvmtl_packed422_format *g = &nvmtl_packed422_gbgr422;
    const nvmtl_packed422_format *u = &nvmtl_packed422_bgrg422;
    const uint8_t y0 = 100, cb = 50, y1 = 200, cr = 250;
    uint8_t pair[4];

    nvmtl_packed422_encode_pair(g, y0, cb, y1, cr, pair);
    require(pair[0] == 100 && pair[1] == 50 && pair[2] == 200 && pair[3] == 250,
            "YUY2 byte order is Y0 Cb Y1 Cr");

    nvmtl_packed422_encode_pair(u, y0, cb, y1, cr, pair);
    require(pair[0] == 50 && pair[1] == 100 && pair[2] == 250 && pair[3] == 200,
            "UYVY byte order is Cb Y0 Cr Y1");

    /* The two formats are different byte orders of the same samples. */
    uint8_t gpair[4], upair[4];
    nvmtl_packed422_encode_pair(g, y0, cb, y1, cr, gpair);
    nvmtl_packed422_encode_pair(u, y0, cb, y1, cr, upair);
    require(memcmp(gpair, upair, 4) != 0, "the two byte orders differ");

    /* A swapped chroma pair must not survive the round trip. */
    uint8_t y0o = 0, cbo = 0, y1o = 0, cro = 0;
    nvmtl_packed422_decode_pair(g, (const uint8_t[]){ 100, 250, 200, 50 }, &y0o, &cbo, &y1o, &cro);
    require(y0o == 100 && cbo == 250 && y1o == 200 && cro == 50, "decode keeps the byte meaning");

    uint8_t sample[4];
    nvmtl_packed422_encode_pair(g, 10, 20, 30, 40, pair);
    nvmtl_packed422_sample(g, pair, 0, sample);
    require(sample[0] == 40 && sample[1] == 10 && sample[2] == 20 && sample[3] == 255,
            "GBGR422 samples (Cr, Y0, Cb, 1)");
    nvmtl_packed422_sample(g, pair, 1, sample);
    require(sample[0] == 40 && sample[1] == 30 && sample[2] == 20 && sample[3] == 255,
            "GBGR422 samples (Cr, Y1, Cb, 1)");

    nvmtl_packed422_encode_pair(u, 10, 20, 30, 40, pair);
    nvmtl_packed422_sample(u, pair, 0, sample);
    require(sample[0] == 40 && sample[1] == 10 && sample[2] == 20 && sample[3] == 255,
            "BGRG422 samples (Cr, Y0, Cb, 1)");
    nvmtl_packed422_sample(u, pair, 1, sample);
    require(sample[0] == 40 && sample[1] == 30 && sample[2] == 20 && sample[3] == 255,
            "BGRG422 samples (Cr, Y1, Cb, 1)");
}

static void test_exhaustive_round_trip(void)
{
    static const nvmtl_packed422_format *formats[] = {
        &nvmtl_packed422_gbgr422, &nvmtl_packed422_bgrg422,
    };
    for (unsigned f = 0; f < sizeof formats / sizeof *formats; f++) {
        const nvmtl_packed422_format *fmt = formats[f];
        for (unsigned v = 0; v < 256; v++) {
            uint8_t pair[4], y0, cb, y1, cr;
            nvmtl_packed422_encode_pair(fmt, (uint8_t)v, 17, (uint8_t)(255 - v), 200, pair);
            require(pair[fmt->luma_byte[0]] == (uint8_t)v, "Y0 lands in its luma lane");
            require(pair[fmt->luma_byte[1]] == (uint8_t)(255 - v), "Y1 lands in its luma lane");
            nvmtl_packed422_decode_pair(fmt, pair, &y0, &cb, &y1, &cr);
            require(y0 == (uint8_t)v && cb == 17 && y1 == (uint8_t)(255 - v) && cr == 200,
                    "pair round-trips");
        }
    }
}

/* ---- colour bars ------------------------------------------------------- */

/* The YCbCr values of pair `p` in frame `frame_index`. The bar that matches the
 * frame index carries a marker that differs in every component. */
static void bar_pair(unsigned frame_index, unsigned p, uint8_t *y0, uint8_t *y1,
                     uint8_t *cb, uint8_t *cr)
{
    const ycbcr_t *bar = &k_bars[p % BARS];
    *y0 = *y1 = bar->y;
    *cb = bar->cb;
    *cr = bar->cr;
    if ((p % BARS) == (frame_index % BARS)) {
        *y0 = (uint8_t)(16 + frame_index * 7);
        *y1 = (uint8_t)(240 - frame_index * 5);
        *cb = (uint8_t)(32 + frame_index * 3);
        *cr = (uint8_t)(224 - frame_index * 3);
    }
}

/* Frames are written into one buffer at per-frame plane offsets. A frame is
 * BARS bars of two pixels, so the 16-pixel width needs no chroma sharing
 * across a bar boundary. Row 0 carries the bars; later rows repeat them so a
 * bad stride shows up as a wrong bar on an odd row. */
static void write_bars(const nvmtl_packed422_format *fmt, uint8_t *frame, size_t bytes_per_row,
                       uint32_t width, uint32_t height, unsigned frame_index)
{
    const unsigned pairs = width / 2u;
    for (uint32_t y = 0; y < height; y++) {
        for (unsigned p = 0; p < pairs; p++) {
            uint8_t y0, y1, cb, cr;
            bar_pair(frame_index, p, &y0, &y1, &cb, &cr);
            nvmtl_packed422_encode_pair(fmt, y0, cb, y1, cr, frame + (size_t)y * bytes_per_row + p * 4u);
        }
    }
}

static void check_bars(const nvmtl_packed422_format *fmt, const uint8_t *frame, size_t bytes_per_row,
                       uint32_t width, uint32_t height, unsigned frame_index)
{
    const unsigned pairs = width / 2u;
    for (uint32_t y = 0; y < height; y++) {
        for (unsigned p = 0; p < pairs; p++) {
            uint8_t y0, y1, cb, cr;
            bar_pair(frame_index, p, &y0, &y1, &cb, &cr);
            uint8_t gy0, gcb, gy1, gcr;
            nvmtl_packed422_decode_pair(fmt, frame + (size_t)y * bytes_per_row + p * 4u,
                                        &gy0, &gcb, &gy1, &gcr);
            require(gy0 == y0 && gcb == cb && gy1 == y1 && gcr == cr, "colour bar round-trips");
        }
    }
}

static void test_colour_bars(void)
{
    enum { W = 16, H = 8 };
    const size_t bpr = 64; /* 32 bytes are needed; 64 exercises row padding */
    static const nvmtl_packed422_format *formats[] = {
        &nvmtl_packed422_gbgr422, &nvmtl_packed422_bgrg422,
    };
    for (unsigned f = 0; f < sizeof formats / sizeof *formats; f++) {
        const nvmtl_packed422_format *fmt = formats[f];
        uint8_t *frame = calloc(1, bpr * H);
        require(frame != NULL, "bar frame allocation");
        write_bars(fmt, frame, bpr, W, H, 0);
        check_bars(fmt, frame, bpr, W, H, 0);

        /* The packed bytes are deterministic per format: pin them. */
        uint64_t hash = 1469598103934665603ull;
        hash = fnv1a(hash, frame, bpr * H);
        const uint64_t want = fmt == &nvmtl_packed422_gbgr422
                                  ? 0xf6df3d328a18d203ull
                                  : 0x94e7413f62b02f63ull;
        if (hash != want) {
            fprintf(stderr, "FAIL colour-bar hash %s: got %016llx want %016llx\n",
                    fmt == &nvmtl_packed422_gbgr422 ? "GBGR422" : "BGRG422",
                    (unsigned long long)hash, (unsigned long long)want);
            exit(1);
        }
        free(frame);
    }
}

/* ---- consecutive frames ------------------------------------------------ */

static void test_consecutive_frames(void)
{
    enum { W = 16, H = 8 };
    const size_t bpr = 64;
    const size_t frame_bytes = bpr * H;
    uint8_t *all = calloc(FRAMES, frame_bytes);
    require(all != NULL, "frame sequence allocation");

    static const nvmtl_packed422_format *formats[] = {
        &nvmtl_packed422_gbgr422, &nvmtl_packed422_bgrg422,
    };
    for (unsigned f = 0; f < sizeof formats / sizeof *formats; f++) {
        const nvmtl_packed422_format *fmt = formats[f];
        uint64_t hashes[FRAMES];
        for (unsigned n = 0; n < FRAMES; n++) {
            uint8_t *frame = all + n * frame_bytes;
            write_bars(fmt, frame, bpr, W, H, n);
            check_bars(fmt, frame, bpr, W, H, n);
            for (unsigned k = 0; k < n; k++)
                require(memcmp(frame, all + k * frame_bytes, frame_bytes) != 0,
                        "consecutive frames differ");
            hashes[n] = fnv1a(1469598103934665603ull, frame, frame_bytes);
        }
        for (unsigned a = 0; a < FRAMES; a++)
            for (unsigned b = a + 1; b < FRAMES; b++)
                require(hashes[a] != hashes[b], "frame hashes are distinct");

        /* A frame's pixels start at its own plane offset and nowhere else. */
        for (unsigned n = 0; n < FRAMES; n++) {
            const uint8_t *frame = all + n * frame_bytes;
            const size_t off = nvmtl_packed422_pair_offset(n * frame_bytes, bpr, 0, 0);
            require(off == n * frame_bytes, "frame plane offset");
            require(frame == all + off, "frame base equals its plane offset");
        }
    }
    free(all);
}

/* ---- IOSurface update and plane offsets -------------------------------- */

static void test_surface_offsets(void)
{
    const uint32_t width = 18, height = 5;
    const size_t bpr = 64;              /* 36 bytes needed; 64 is the padded row */
    const size_t plane_base = 4096;     /* surface plane may start inside a larger allocation */
    const size_t alloc = plane_base + bpr * height;

    require(nvmtl_packed422_row_bytes(width) == 36, "row needs width * 2 bytes");
    require(nvmtl_packed422_plane_bytes(height, bpr) == 320, "plane spans padded rows");
    require(nvmtl_packed422_pitch_ok(bpr, width, 0), "padded row is a valid pitch");
    require(nvmtl_packed422_pitch_ok(bpr, width, 32), "padded row is 32-byte aligned");
    require(!nvmtl_packed422_pitch_ok(38, width, 0), "38 cannot hold two whole pairs per row");
    require(!nvmtl_packed422_pitch_ok(34, width, 0), "34 is under the 36-byte row");
    require(!nvmtl_packed422_pitch_ok(36, width, 32), "36 is not 32-byte aligned");
    require(!nvmtl_packed422_pitch_ok(64, 0, 0), "zero width is refused");
    require(!nvmtl_packed422_rect_fits(plane_base, 0, alloc, 0, 0, 2, 1), "zero pitch is refused");

    /* Pair and luma offsets for both byte orders on a padded row. */
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            const size_t pair = plane_base + (size_t)y * bpr + (size_t)(x / 2u) * 4u;
            require(nvmtl_packed422_pair_offset(plane_base, bpr, x, y) == pair, "pair offset");
            require(nvmtl_packed422_pixel_offset(&nvmtl_packed422_gbgr422, plane_base, bpr, x, y) ==
                        pair + (x & 1u) * 2u,
                    "YUY2 luma offset");
            require(nvmtl_packed422_pixel_offset(&nvmtl_packed422_bgrg422, plane_base, bpr, x, y) ==
                        pair + 1u + (x & 1u) * 2u,
                    "UYVY luma offset");
        }
    }

    /* A dirty rectangle is widened to whole pairs; an odd start shares the
     * pair with x-1 rather than shifting the chroma. */
    uint32_t rx = 3, rw = 5;
    require(nvmtl_packed422_expand_rect(&rx, &rw, width), "odd rect widens");
    require(rx == 2 && rw == 6, "rect (3,5) -> (2,6)");
    rx = 0; rw = 1;
    require(nvmtl_packed422_expand_rect(&rx, &rw, width) && rx == 0 && rw == 2, "rect (0,1) -> (0,2)");
    rx = 16; rw = 2;
    require(nvmtl_packed422_expand_rect(&rx, &rw, width) && rx == 16 && rw == 2, "rect (16,2) stays");
    rx = 17; rw = 2;
    require(!nvmtl_packed422_expand_rect(&rx, &rw, width), "rect past the width is refused");
    rx = 0; rw = 0;
    require(!nvmtl_packed422_expand_rect(&rx, &rw, width), "empty rect is refused");

    require(nvmtl_packed422_rect_fits(plane_base, bpr, alloc, 0, 0, width, height), "whole surface fits");
    require(nvmtl_packed422_rect_fits(plane_base, bpr, alloc, 0, height - 1, width, 1), "last row fits");
    require(!nvmtl_packed422_rect_fits(plane_base, bpr, alloc, 0, height, 2, 1), "row past the plane is refused");
    /* The last row ends after its own pixels, not after a whole padded row. */
    require(nvmtl_packed422_rect_fits(plane_base, bpr, plane_base + 292, 0, height - 1, width, 1),
            "last row ends at its last pixel");
    require(!nvmtl_packed422_rect_fits(plane_base, bpr, plane_base + 291, 0, height - 1, width, 1),
            "one byte short of the last pixel is refused");
    require(!nvmtl_packed422_rect_fits(plane_base, bpr, alloc, 1, 0, 2, 1), "odd x is refused");
    require(!nvmtl_packed422_rect_fits(plane_base, bpr, alloc, 0, 0, 3, 1), "odd width is refused");
    require(!nvmtl_packed422_rect_fits(alloc + 1, bpr, alloc, 0, 0, 2, 1), "plane past alloc is refused");
}

/* ---- support gate ------------------------------------------------------ */

static int parse_u32(const char *s, uint32_t *out)
{
    char *end = NULL;
    if (!s || !s[0]) return 0;
    unsigned long v = strtoul(s, &end, 0);
    if (!end || *end || v > 0xfffffffful) return 0;
    *out = (uint32_t)v;
    return 1;
}

static unsigned run_support_fixture(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); exit(1); }
    char *line = NULL;
    size_t cap = 0;
    unsigned cases = 0, failed = 0;
    while (getline(&line, &cap, f) >= 0) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r' || line[0] == '\0') continue;
        char *fields[10];
        int n = 0;
        char *save = NULL;
        for (char *p = strtok_r(line, "\t\r\n", &save); p && n < 10; p = strtok_r(NULL, "\t\r\n", &save))
            fields[n++] = p;
        if (n != 10) { fprintf(stderr, "FAIL support fixture line has %d fields\n", n); failed++; continue; }

        uint32_t mtl, vk, bpp, bpe, lin, opt, want_lin, want_opt, want_direct;
        if (!parse_u32(fields[1], &mtl) || !parse_u32(fields[2], &vk) || !parse_u32(fields[3], &bpp) ||
            !parse_u32(fields[4], &bpe) || !parse_u32(fields[5], &lin) || !parse_u32(fields[6], &opt) ||
            !parse_u32(fields[7], &want_lin) || !parse_u32(fields[8], &want_opt) ||
            !parse_u32(fields[9], &want_direct)) {
            fprintf(stderr, "FAIL %s: bad field\n", fields[0]); failed++; continue;
        }
        const nvmtl_packed422_format *fmt = nvmtl_packed422_for_mtl(mtl);
        const unsigned got_lin = (unsigned)nvmtl_packed422_linear_alias_supported(lin);
        const unsigned got_opt = (unsigned)nvmtl_packed422_optimal_image_supported(opt);
        const unsigned got_direct = (unsigned)nvmtl_packed422_direct_image_supported(lin, opt);
        const int ok = fmt && fmt->vk_format == vk && fmt->bytes_per_pixel == bpp &&
                       fmt->bytes_per_element == bpe && got_lin == want_lin &&
                       got_opt == want_opt && got_direct == want_direct;
        if (!ok) {
            fprintf(stderr,
                    "FAIL %s: fmt %s vk %u/%u bpp %u/%u bpe %u/%u "
                    "lin %u/%u opt %u/%u direct %u/%u\n",
                    fields[0], fmt ? "yes" : "no", fmt ? fmt->vk_format : 0u, vk,
                    fmt ? fmt->bytes_per_pixel : 0u, bpp, fmt ? fmt->bytes_per_element : 0u, bpe,
                    got_lin, want_lin, got_opt, want_opt, got_direct, want_direct);
            failed++;
            continue;
        }
        printf("ok   %s\n", fields[0]);
        cases++;
    }
    free(line);
    fclose(f);
    printf("packed 4:2:2 support: %u fixture case(s), %u failed\n", cases, failed);
    return failed || !cases;
}

int main(int argc, char **argv)
{
    const char *fixture = argc > 1 ? argv[1] : "tests/fixtures/packed_yuv422_support.tsv";

    test_format_table();
    test_chroma_order();
    test_exhaustive_round_trip();
    test_colour_bars();
    test_consecutive_frames();
    test_surface_offsets();
    if (run_support_fixture(fixture)) return 1;

    printf("packed 4:2:2: colour bars, chroma order, %u frames and IOSurface offsets passed\n", FRAMES);
    return 0;
}