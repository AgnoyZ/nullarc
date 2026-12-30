// DCN 3.1.4 (Radeon 780M / Phoenix) eDP0 3072x1920 @ 120 Hz DML register plan & pure-C11
// DisplayID 2.0 / DPCD ILR / CRB segment helpers.
//
// Derived from the Linux amdgpu DCN 3.1.4 Display Mode Library (DML) solver for:
//   eDP0: 3072x1920 @ 119.9999 Hz (pclk = 783.824 MHz, HT=3232, VT=2021, 10 bpc, 4xHBR3,
//         gpuvm_enable = 1, DET0 = 384 KB, COMPBUF = 1024 KB, LPDDR5X) + secondary 1080p@120 pipe.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define EDP120_PANEL_HA          3072U
#define EDP120_PANEL_HT          3232U
#define EDP120_PANEL_HFP         48U
#define EDP120_PANEL_HSW         32U
#define EDP120_PANEL_HBE         112U   // HSW + HBP = 32 + 80
#define EDP120_PANEL_VA          1920U
#define EDP120_PANEL_VT          2021U
#define EDP120_PANEL_VFP         6U
#define EDP120_PANEL_VSW         6U
#define EDP120_PANEL_VBE         95U    // VSW + VBP = 6 + 89
#define EDP120_PCLK_60_HZ        391920000U
#define EDP120_PCLK_120_HZ       783824000U

#define EDP120_DISPCLK_KHZ       795621U
#define EDP120_DPPCLK_KHZ        787744U
#define EDP120_VSTARTUP          100U
#define EDP120_VUPDATE_OFFSET    808U
#define EDP120_VUPDATE_WIDTH     204U
#define EDP120_VREADY_OFFSET     267U
#define EDP120_VREADY_AFTER_VS   0U
#define EDP120_UNBOUNDED_REQ     0U
#define EDP120_CRB_TOTAL_SEGS    28U   // 28 x 64 KB = 1792 KB total DCN 3.1.4 CRB
#define EDP120_DET0_SEGS         6U    // 384 KB (Linux DCN3_14_DEFAULT_DET_SIZE)
#define EDP120_COMPBUF_SEGS      16U   // 1024 KB compressed buffer target
#define EDP120_ILR_HBR3_200KHZ   40500U // 40500 * 200 kHz = 8.10 Gbps (HBR3)

#define EDP120_WM_URG            0x000000cfU  // 8.64 us @ 24 MHz
#define EDP120_WM_TRIP           0x00000060U  // 4.00 us @ 24 MHz
#define EDP120_WM_SR_ENT         0x00000372U  // 36.78 us @ 24 MHz
#define EDP120_WM_SR_ENT_Z8      0x000038caU  // 605.78 us @ 24 MHz
#define EDP120_WM_SR_EXT         0x00000342U  // 34.78 us @ 24 MHz
#define EDP120_WM_SR_EXT_Z8      0x00002502U  // 394.78 us @ 24 MHz
#define EDP120_WM_DRAM_CHG_MIN   0x0000030bU  // 32.48 us @ 24 MHz
#define EDP120_WM_FRAC_NOM       0x000001ffU
#define EDP120_WM_FRAC_FLIP      0x0000026cU

typedef struct {
    uint32_t reg;
    uint32_t val;
    const char *name;
} dml_reg_w_t;

static const dml_reg_w_t kEdp120HubpRegs[] = {
    { 0x03ab6, 0x00000100U, "HUBP0_HUBPREQ_DEBUG_DB" },
    { 0x03ae9, 0x00000056U, "HUBP0_DCN_EXPANSION_MODE" },
    { 0x03ab1, 0x055d1b40U, "HUBP0_DCHUBP_REQ_SIZE_CONFIG" },
    { 0x03ab2, 0x00000000U, "HUBP0_DCHUBP_REQ_SIZE_CONFIG_C" },
    { 0x03b04, 0x005f0003U, "HUBP0_BLANK_OFFSET_0" },
    { 0x03b05, 0x00001f80U, "HUBP0_BLANK_OFFSET_1" },
    { 0x03b06, 0x000062f6U, "HUBP0_DST_DIMENSIONS" },
    { 0x03b07, 0x00000006U, "HUBP0_DST_AFTER_SCALER" },
    { 0x03b1d, 0x00003eb5U, "HUBP0_REF_FREQ_TO_PIX_FREQ" },
    { 0x03b0b, 0x00000031U, "HUBP0_VBLANK_PARAMETERS_1" },
    { 0x03b12, 0x00000200U, "HUBP0_NOM_PARAMETERS_0" },
    { 0x03b13, 0x000018bdU, "HUBP0_NOM_PARAMETERS_1" },
    { 0x03b16, 0x00000020U, "HUBP0_NOM_PARAMETERS_4" },
    { 0x03b17, 0x00000317U, "HUBP0_NOM_PARAMETERS_5" },
    { 0x03b1b, 0x0000005eU, "HUBP0_PER_LINE_DELIVERY" },
    { 0x03b0c, 0x00000000U, "HUBP0_VBLANK_PARAMETERS_2" },
    { 0x03b14, 0x00000000U, "HUBP0_NOM_PARAMETERS_2" },
    { 0x03b15, 0x00000000U, "HUBP0_NOM_PARAMETERS_3" },
    { 0x03b18, 0x00000000U, "HUBP0_NOM_PARAMETERS_6" },
    { 0x03b19, 0x00000000U, "HUBP0_NOM_PARAMETERS_7" },
    { 0x03aea, 0x018b0000U, "HUBP0_DCN_TTU_QOS_WM" },
    { 0x03aec, 0x080007d6U, "HUBP0_DCN_SURF0_TTU_CNTL0" },
    { 0x03aee, 0x08000000U, "HUBP0_DCN_SURF1_TTU_CNTL0" },
    { 0x03af0, 0x080007d6U, "HUBP0_DCN_CUR0_TTU_CNTL0" },
    { 0x03b10, 0x00000031U, "HUBP0_FLIP_PARAMETERS_1" },
    { 0x03b08, 0x130aaaaaU, "HUBP0_PREFETCH_SETTINGS" },
    { 0x03b09, 0x00080000U, "HUBP0_PREFETCH_SETTINGS_C" },
    { 0x03b0a, 0x00000405U, "HUBP0_VBLANK_PARAMETERS_0" },
    { 0x03b0f, 0x00000405U, "HUBP0_FLIP_PARAMETERS_0" },
    { 0x03b0d, 0x00000062U, "HUBP0_VBLANK_PARAMETERS_3" },
    { 0x03b0e, 0x00000062U, "HUBP0_VBLANK_PARAMETERS_4" },
    { 0x03b11, 0x00000062U, "HUBP0_FLIP_PARAMETERS_2" },
    { 0x03b1a, 0x0000002eU, "HUBP0_PER_LINE_DELIVERY_PRE" },
    { 0x03aed, 0x000003e6U, "HUBP0_DCN_SURF0_TTU_CNTL1" },
    { 0x03aef, 0x00000000U, "HUBP0_DCN_SURF1_TTU_CNTL1" },
    { 0x03af1, 0x000003e6U, "HUBP0_DCN_CUR0_TTU_CNTL1" },
    { 0x03af3, 0x00000000U, "HUBP0_DCN_CUR1_TTU_CNTL1" },
    { 0x03aeb, 0xe00024b9U, "HUBP0_DCN_GLOBAL_TTU_CNTL" },
};

typedef struct {
    uint32_t pixel_clock_khz;
    uint16_t h_active, h_blank, h_fp, h_sw;
    uint16_t v_active, v_blank, v_fp, v_sw;
    bool h_pos, v_pos;
} edp120_timing_t;

// Locate target_200khz (e.g. 40500 -> 8.10 Gbps HBR3) in eDP 1.4 DPCD 0x0010..0x001f ILR table.
// Returns 0..7 on match, or 0xff if absent.
static inline uint8_t edp120_find_ilr_index(const uint8_t ilr[16], uint16_t target_200khz) {
    if (!ilr || !target_200khz) return 0xffU;
    for (uint8_t i = 0; i < 8U; i++) {
        const uint16_t raw = (uint16_t)ilr[i * 2U] | (uint16_t)((uint16_t)ilr[i * 2U + 1U] << 8U);
        if (raw == 0U) break;
        if (raw == target_200khz) return i;
    }
    return 0xffU;
}

// Validate EDID base block checksum/header and ensure any Monitor Range Limits (0xfd) descriptor
// does not cap vertical refresh below 120 Hz.
static inline int edp120_edid_base_allows_120hz(const uint8_t edid0[128]) {
    if (!edid0) return -1;
    static const uint8_t kHdr[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
    if (memcmp(edid0, kHdr, 8) != 0) return -1;
    uint8_t sum = 0;
    for (unsigned i = 0; i < 128U; i++) sum = (uint8_t)(sum + edid0[i]);
    if (sum != 0U) return -1;
    for (unsigned off = 54U; off <= 108U; off += 18U) {
        if (edid0[off] == 0U && edid0[off + 1U] == 0U && edid0[off + 2U] == 0U && edid0[off + 3U] == 0xfdU) {
            const uint8_t max_v = edid0[off + 6U];
            const uint8_t v_off = (edid0[off + 4U] & 0x02U) ? 255U : 0U;
            if ((uint16_t)max_v + v_off > 0U && (uint16_t)max_v + v_off < 120U) return 0;
        }
    }
    return 1;
}

// Parse a 128-byte EDID DisplayID 2.0 extension block (tag 0x70) and extract a matching
// Type VII Detailed Timing descriptor (block tag 0x21) at ~120 Hz (115..125 Hz).
static inline bool edp120_parse_displayid2_type7_120hz(const uint8_t ext[128],
                                                       uint16_t want_ha, uint16_t want_va,
                                                       edp120_timing_t *out) {
    if (!ext || ext[0] != 0x70U) return false;
    uint8_t outer_sum = 0;
    for (unsigned i = 0; i < 128U; i++) outer_sum = (uint8_t)(outer_sum + ext[i]);
    if (outer_sum != 0U) return false;

    const uint8_t ver = ext[1];
    const uint8_t payload_len = ext[2];
    if ((ver & 0xf0U) != 0x20U || payload_len == 0U || (unsigned)payload_len > 121U) return false;

    // DisplayID section checksum covers ext[1 .. 5 + payload_len] (header + payload + checksum byte).
    uint8_t did_sum = 0;
    for (unsigned i = 1U; i <= 5U + (unsigned)payload_len; i++) did_sum = (uint8_t)(did_sum + ext[i]);
    if (did_sum != 0U) return false;

    unsigned pos = 5U;
    const unsigned end = 5U + (unsigned)payload_len;
    while (pos + 3U <= end) {
        const uint8_t btag = ext[pos];
        const uint8_t brev = ext[pos + 1U];
        const uint8_t blen = ext[pos + 2U];
        pos += 3U;
        if (pos + blen > end) break;
        if (btag == 0x21U) {
            // DisplayID 2.0 Type VII timing descriptor size is 20 + ((brev >> 4) & 0x7) bytes.
            const unsigned dsz = 20U + ((unsigned)(brev >> 4U) & 0x07U);
            for (unsigned off = 0U; off + dsz <= blen; off += dsz) {
                const uint8_t *d = &ext[pos + off];
                // Pixel clock in kHz = (u24_le(d[0..2]) + 1)
                const uint32_t pclk_khz = ((uint32_t)d[0] | ((uint32_t)d[1] << 8U) | ((uint32_t)d[2] << 16U)) + 1U;
                const uint16_t ha = (uint16_t)(((uint16_t)d[4] | ((uint16_t)d[5] << 8U)) + 1U);
                const uint16_t hb = (uint16_t)(((uint16_t)d[6] | ((uint16_t)d[7] << 8U)) + 1U);
                const uint16_t hfp = (uint16_t)(((uint16_t)d[8] | ((uint16_t)(d[9] & 0x7fU) << 8U)) + 1U);
                const bool h_pos = (d[9] & 0x80U) != 0U;
                const uint16_t hsw = (uint16_t)(((uint16_t)d[10] | ((uint16_t)d[11] << 8U)) + 1U);
                const uint16_t va = (uint16_t)(((uint16_t)d[12] | ((uint16_t)d[13] << 8U)) + 1U);
                const uint16_t vb = (uint16_t)(((uint16_t)d[14] | ((uint16_t)d[15] << 8U)) + 1U);
                const uint16_t vfp = (uint16_t)(((uint16_t)d[16] | ((uint16_t)(d[17] & 0x7fU) << 8U)) + 1U);
                const bool v_pos = (d[17] & 0x80U) != 0U;
                const uint16_t vsw = (uint16_t)(((uint16_t)d[18] | ((uint16_t)d[19] << 8U)) + 1U);

                const uint64_t total_px = (uint64_t)(ha + hb) * (uint64_t)(va + vb);
                if (!total_px) continue;
                const uint64_t mhz = ((uint64_t)pclk_khz * 1000000ULL) / total_px;
                if ((want_ha == 0U || ha == want_ha) && (want_va == 0U || va == want_va) &&
                    mhz >= 115000ULL && mhz <= 125000ULL) {
                    if (out) {
                        out->pixel_clock_khz = pclk_khz;
                        out->h_active = ha;
                        out->h_blank = hb;
                        out->h_fp = hfp;
                        out->h_sw = hsw;
                        out->v_active = va;
                        out->v_blank = vb;
                        out->v_fp = vfp;
                        out->v_sw = vsw;
                        out->h_pos = h_pos;
                        out->v_pos = v_pos;
                    }
                    return true;
                }
            }
        }
        pos += blen;
    }
    return false;
}

// Compute safe two-step DCN 3.1.4 CRB segment reprogramming so total allocated segments across
// DET0..3 + COMPBUF never exceed EDP120_CRB_TOTAL_SEGS (28 x 64 KB = 1792 KB) at any step.
static inline void edp120_plan_crb_segments(uint32_t det1_segs, uint32_t det2_segs, uint32_t det3_segs,
                                            uint32_t comp_cur_segs,
                                            uint32_t *pre_comp_out, uint32_t *det0_out,
                                            uint32_t *post_comp_out) {
    const uint32_t other = (det1_segs & 7U) + (det2_segs & 7U) + (det3_segs & 7U);
    uint32_t det0 = EDP120_DET0_SEGS;
    if (other + det0 + 2U > EDP120_CRB_TOTAL_SEGS) {
        det0 = (EDP120_CRB_TOTAL_SEGS > other + 2U) ? (EDP120_CRB_TOTAL_SEGS - other - 2U) : 3U;
    }
    uint32_t pre_comp = comp_cur_segs & 0x1fU;
    if (det0 + other + pre_comp > EDP120_CRB_TOTAL_SEGS) {
        pre_comp = (EDP120_CRB_TOTAL_SEGS > det0 + other) ? (EDP120_CRB_TOTAL_SEGS - det0 - other) : 2U;
    }
    uint32_t post_comp = EDP120_COMPBUF_SEGS;
    if (det0 + other + post_comp > EDP120_CRB_TOTAL_SEGS) {
        post_comp = (EDP120_CRB_TOTAL_SEGS > det0 + other) ? (EDP120_CRB_TOTAL_SEGS - det0 - other) : pre_comp;
    }
    if (pre_comp_out) *pre_comp_out = pre_comp;
    if (det0_out) *det0_out = det0;
    if (post_comp_out) *post_comp_out = post_comp;
}
