/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_gfx11_spi_baryc.h - Wave 18C (Item 273): shared GFX11 R_0286E0_SPI_BARYC_CNTL 1x whitelist.
 *
 * GFX11 R_0286E0_SPI_BARYC_CNTL bit layout (amdgfxregs.h):
 *   POS_FLOAT_LOCATION[17:16]  0 = CENTER, 1 = CENTROID, 2 = SAMPLE, 3 = reserved
 *   POS_FLOAT_ULC[20]          unsupported on the 1x G1/G2 pipelines
 *   FRONT_FACE_ALL_BITS[24]    unsupported on the 1x G1/G2 pipelines
 *
 * Safe 1x values:
 *   0x00020000  POS_FLOAT_LOCATION=SAMPLE(2), ULC=0, FRONT_FACE_ALL_BITS=0 -- always valid
 *   0x00000000  POS_FLOAT_LOCATION=CENTER(0), ULC=0, FRONT_FACE_ALL_BITS=0 -- valid only when the PS
 *               enables POS_x/y/z/w_FLOAT_ENA (0x00000F00) in SPI_PS_INPUT_ENA/ADDR (the single 1x sample
 *               location is the pixel centre, so CENTER matches the live G1 rounded-rect contract).
 * Every other bit (CENTROID=0x00010000, reserved=0x00030000, POS_FLOAT_ULC=bit20, FRONT_FACE_ALL_BITS=bit24,
 * any other bit) is rejected fail-closed.
 *
 * Shared contract for the AIR loader layout validator and the Native Render G1/G2 runtime validators.
 */
#ifndef NVMTL_GFX11_SPI_BARYC_H
#define NVMTL_GFX11_SPI_BARYC_H

#include <stdint.h>

#define NVMTL_GFX11_SPI_BARYC_SAMPLE          0x00020000u
#define NVMTL_GFX11_SPI_BARYC_CENTER          0x00000000u
#define NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK  0x00000F00u
#define NVMTL_GFX11_SPI_BARYC_VALID_MASK      0x00030000u

/* Raw 1x whitelist: accepts exactly SAMPLE or CENTER with every other bit zero. */
static inline int nvmtl_gfx11_spi_baryc_valid_1x_raw(uint32_t cntl)
{
    return (cntl == NVMTL_GFX11_SPI_BARYC_SAMPLE ||
            cntl == NVMTL_GFX11_SPI_BARYC_CENTER) ? 1 : 0;
}

/* 1x whitelist with the PS fragment-coordinate enable: CENTER is only valid when SPI_PS_INPUT_ENA has at
 * least one POS_x/y/z/w_FLOAT_ENA bit (0x00000F00). */
static inline int nvmtl_gfx11_spi_baryc_valid(uint32_t cntl, uint32_t spi_ps_input_ena)
{
    if ((cntl & ~NVMTL_GFX11_SPI_BARYC_VALID_MASK) != 0u)
        return 0;
    if (cntl == NVMTL_GFX11_SPI_BARYC_SAMPLE)
        return 1;
    if (cntl == NVMTL_GFX11_SPI_BARYC_CENTER)
        return (spi_ps_input_ena & NVMTL_GFX11_SPI_BARYC_POS_FLOAT_MASK) != 0u;
    return 0;
}

#endif /* NVMTL_GFX11_SPI_BARYC_H */
