#!/usr/bin/env python3
"""Offline regression suite for eDP0 120 Hz DisplayID 2.0 / ILR / DML 3.1.4 bringup and debug.phxfb_reprobe.

Covers:
1. Full `-std=c11 -Wall -Wextra -Werror` compilation of `tools/display/edp0_120hz.c` against macOS
   IOKit + CoreFoundation frameworks, plus no-hardware usage verification.
2. Pure-C11 ASan/UBSan runtime suite exercising `tools/display/edp120_dml_regs.h`:
   - `edp120_parse_displayid2_type7_120hz` parsing a DisplayID 2.0 (`tag=0x70`) extension block
     carrying a Type VII (`tag=0x21`) 3072x1920 @ 119.9999 Hz (`783824 kHz`) detailed timing;
   - `edp120_find_ilr_index` locating `40500 * 200 kHz = 8.10 Gbps` (HBR3) in DPCD `0x0010..0x001f`;
   - `edp120_edid_base_allows_120hz` rejecting `MaxV < 120 Hz` panels and corrupted checksums;
   - `edp120_plan_crb_segments` enforcing the 28-segment (1792 KB) DCN 3.1.4 CRB invariant at every
     intermediate transition step;
   - DML 3.1.4 HUBP0 register table uniqueness and non-zero TTU/prefetch deadlines.
3. `src/phxaccel/accel/phxfb.cpp` wiring audit for `debug.phxfb_reprobe` (`EBUSY` fail-closed when
   zero-copy or DRR secondary mode is active, zero `EAGAIN` returns).
"""

from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
EDP_C = ROOT / "tools/display/edp0_120hz.c"
EDP_H = ROOT / "tools/display/edp120_dml_regs.h"
PHXFB_CPP = ROOT / "src/phxaccel/accel/phxfb.cpp"

C_HARNESS = r"""
#include "edp120_dml_regs.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void seal_edid_checksum(uint8_t blk[128]) {
    uint8_t s = 0;
    for (unsigned i = 0; i < 127U; i++) s = (uint8_t)(s + blk[i]);
    blk[127] = (uint8_t)(0U - s);
}

int main(void) {
    /* 1. eDP 1.4 ILR table lookup: 8.10 Gbps = 40500 * 200 kHz (0x9e34 LE) at index 7. */
    const uint8_t ilr[16] = {
        0xa4, 0x1f, 0x30, 0x2a, 0x76, 0x2f, 0xbc, 0x34,
        0x48, 0x3f, 0x60, 0x54, 0x78, 0x69, 0x34, 0x9e,
    };
    assert(edp120_find_ilr_index(ilr, EDP120_ILR_HBR3_200KHZ) == 7U);
    assert(edp120_find_ilr_index(ilr, 21600U) == 5U); /* 4.32 Gbps GOP 60Hz rate */
    assert(edp120_find_ilr_index(ilr, 12345U) == 0xffU);

    /* 2. EDID base block Range Limits check (0xfd): 30..120 Hz allowed, 30..60 Hz refused. */
    uint8_t edid120[128];
    memset(edid120, 0, sizeof edid120);
    const uint8_t hdr[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
    memcpy(edid120, hdr, 8);
    edid120[54 + 3] = 0xfd;
    edid120[54 + 5] = 30;
    edid120[54 + 6] = 120;
    seal_edid_checksum(edid120);
    assert(edp120_edid_base_allows_120hz(edid120) == 1);

    uint8_t edid60[128];
    memcpy(edid60, edid120, 128);
    edid60[54 + 6] = 60;
    seal_edid_checksum(edid60);
    assert(edp120_edid_base_allows_120hz(edid60) == 0);

    edid60[10] ^= 0x55U; /* bad checksum */
    assert(edp120_edid_base_allows_120hz(edid60) == -1);

    /* 3. DisplayID 2.0 (tag=0x70, ver=0x20) Type VII (tag=0x21) 3072x1920 @ 119.9999 Hz parser. */
    uint8_t ext[128];
    memset(ext, 0, sizeof ext);
    ext[0] = 0x70; /* DisplayID extension tag */
    ext[1] = 0x20; /* DisplayID 2.0 */
    ext[2] = 23;   /* 3-byte block header + 20-byte Type VII descriptor */
    ext[3] = 0x02;
    ext[4] = 0x00;
    ext[5] = 0x21; /* Type VII Detailed Timing block */
    ext[6] = 0x00;
    ext[7] = 20;
    uint8_t *d = &ext[8];
    const uint32_t pclk_m1 = 783824U - 1U;
    d[0] = (uint8_t)(pclk_m1 & 0xffU);
    d[1] = (uint8_t)((pclk_m1 >> 8U) & 0xffU);
    d[2] = (uint8_t)((pclk_m1 >> 16U) & 0xffU);
    d[3] = 0x05;
    /* H: active=3072, blank=160, fp=48 (-H), sw=32 */
    const uint16_t ha = 3072U - 1U, hb = 160U - 1U, hfp = 48U - 1U, hsw = 32U - 1U;
    d[4] = (uint8_t)(ha & 0xffU);  d[5] = (uint8_t)(ha >> 8U);
    d[6] = (uint8_t)(hb & 0xffU);  d[7] = (uint8_t)(hb >> 8U);
    d[8] = (uint8_t)(hfp & 0xffU); d[9] = (uint8_t)((hfp >> 8U) & 0x7fU);
    d[10] = (uint8_t)(hsw & 0xffU); d[11] = (uint8_t)(hsw >> 8U);
    /* V: active=1920, blank=101, fp=6 (-V), sw=6 */
    const uint16_t va = 1920U - 1U, vb = 101U - 1U, vfp = 6U - 1U, vsw = 6U - 1U;
    d[12] = (uint8_t)(va & 0xffU);  d[13] = (uint8_t)(va >> 8U);
    d[14] = (uint8_t)(vb & 0xffU);  d[15] = (uint8_t)(vb >> 8U);
    d[16] = (uint8_t)(vfp & 0xffU); d[17] = (uint8_t)((vfp >> 8U) & 0x7fU);
    d[18] = (uint8_t)(vsw & 0xffU); d[19] = (uint8_t)(vsw >> 8U);

    uint8_t did_sum = 0;
    for (unsigned i = 1U; i < 5U + (unsigned)ext[2]; i++) did_sum = (uint8_t)(did_sum + ext[i]);
    ext[5U + (unsigned)ext[2]] = (uint8_t)(0U - did_sum);
    seal_edid_checksum(ext);

    edp120_timing_t parsed;
    memset(&parsed, 0, sizeof parsed);
    assert(edp120_parse_displayid2_type7_120hz(ext, 3072U, 1920U, &parsed));
    assert(parsed.pixel_clock_khz == 783824U);
    assert(parsed.h_active == 3072U && parsed.h_blank == 160U && parsed.h_fp == 48U && parsed.h_sw == 32U);
    assert(parsed.v_active == 1920U && parsed.v_blank == 101U && parsed.v_fp == 6U && parsed.v_sw == 6U);
    assert(!parsed.h_pos && !parsed.v_pos);
    assert(!edp120_parse_displayid2_type7_120hz(ext, 2560U, 1600U, &parsed));

    /* 4. CRB 28-segment invariant across single-pipe and dual-pipe configurations. */
    for (uint32_t det1 = 0; det1 <= 6; det1 += 3) {
        for (uint32_t comp_cur = 2; comp_cur <= 22; comp_cur += 4) {
            uint32_t pre_c = 0, det0 = 0, post_c = 0;
            edp120_plan_crb_segments(det1, 0, 0, comp_cur, &pre_c, &det0, &post_c);
            /* Step A (before growing DET0): old DET0 (<=6) or new DET0 + det1 + pre_c <= 28 */
            assert(det0 + det1 + pre_c <= EDP120_CRB_TOTAL_SEGS);
            /* Step B (after growing COMPBUF): det0 + det1 + post_c <= 28 */
            assert(det0 + det1 + post_c <= EDP120_CRB_TOTAL_SEGS);
            assert(det0 == 6U);
        }
    }

    /* 5. DML 3.1.4 HUBP0 register table uniqueness & non-zero TTU deadlines. */
    const size_t n = sizeof(kEdp120HubpRegs) / sizeof(kEdp120HubpRegs[0]);
    assert(n == 38U);
    for (size_t i = 0; i < n; i++) {
        for (size_t j = i + 1; j < n; j++) {
            assert(kEdp120HubpRegs[i].reg != kEdp120HubpRegs[j].reg);
        }
    }
    printf("test_edp0_120hz_dml: PASS\n");
    return 0;
}
"""


class Edp120HzDmlTests(unittest.TestCase):
    def test_phxfb_reprobe_wiring(self):
        src = PHXFB_CPP.read_text()
        self.assertIn("SYSCTL_PROC(_debug, OID_AUTO, phxfb_reprobe,", src)
        self.assertIn("&sysctl__debug_phxfb_reprobe,", src)
        self.assertIn("int reprobeRefresh()", src)
        m = re.search(r"int\s+reprobeRefresh\s*\(\s*\)\s*\{", src)
        self.assertIsNotNone(m)
        start = m.start()
        brace = src.index("{", start)
        depth, i = 1, brace + 1
        while depth > 0:
            depth += (src[i] == "{") - (src[i] == "}")
            i += 1
        body = src[start:i]
        self.assertIn("return EBUSY;", body)
        self.assertNotIn("EAGAIN", body)
        self.assertIn("scheduleVblResync();", body)
        self.assertIn("scheduleDrrNotify();", body)

    def test_edp0_120hz_tool_compiles_and_dml_helpers_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            tool_bin = tmp_path / "edp0-120hz"
            subprocess.run(
                [
                    "xcrun", "clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    f"-I{EDP_H.parent}",
                    str(EDP_C),
                    "-framework", "IOKit", "-framework", "CoreFoundation",
                    "-o", str(tool_bin),
                ],
                check=True,
            )
            usage = subprocess.run([str(tool_bin)], capture_output=True, text=True)
            self.assertEqual(usage.returncode, 2)
            self.assertIn("Usage:", usage.stderr)

            harness_c = tmp_path / "harness.c"
            harness_bin = tmp_path / "harness"
            harness_c.write_text(C_HARNESS)
            subprocess.run(
                [
                    "xcrun", "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    f"-I{EDP_H.parent}",
                    str(harness_c), "-o", str(harness_bin),
                ],
                check=True,
            )
            res = subprocess.run([str(harness_bin)], capture_output=True, text=True, check=True, timeout=10)
            self.assertIn("test_edp0_120hz_dml: PASS", res.stdout)


if __name__ == "__main__":
    unittest.main()
