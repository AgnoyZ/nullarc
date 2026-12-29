/* Focused offline tests for sparse GFX11 fragment color-output metadata. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvmtl_air_nir_gfx_layout.h"

static int failures;
#define CHECK(label, condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL %s\n", label); \
        failures++; \
    } \
} while (0)

static void init_fragment(nullarc_air_nir_graphics_result_t *r)
{
    static uint32_t isa[] = {0xBF9F0000u, NVMTL_AIR_NIR_GFX_S_ENDPGM};
    memset(r, 0, sizeof *r);
    r->struct_size = (uint32_t)sizeof *r;
    r->abi_version = NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION;
    r->stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    r->reason = NULLARC_AIR_NIR_GFX_REASON_OK;
    r->isa = (uint8_t *)(void *)isa;
    r->isa_bytes = sizeof isa;
    r->wave_size = 32u;
    r->spi_ps_input_ena = 2u;
    r->spi_ps_input_addr = 2u;
    r->spi_ps_in_control = NVMTL_AIR_NIR_GFX_SPI_PS_IN_CONTROL_W32;
    r->spi_baryc_cntl = 0x00020000u;
    r->db_shader_control = NVMTL_AIR_NIR_GFX_DB_SHADER_Z_ORDER_EARLY_LATE;
    r->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    r->desc_table_sgpr_offset = NVMTL_AIR_NIR_GFX_SGPR_NONE;
    r->attr_ring_sgpr_offset = NVMTL_AIR_NIR_GFX_SGPR_NONE;
}

static int validate_pair(uint32_t format, uint32_t mask, char *err, size_t err_len)
{
    nullarc_air_nir_graphics_result_t r;
    init_fragment(&r);
    r.spi_shader_col_format = format;
    r.cb_shader_mask = mask;
    return nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, err_len);
}

int main(void)
{
    char err[192];
    CHECK("MRT0", validate_pair(0x00000004u, 0x0000000Fu, err, sizeof err) == 0);
    CHECK("MRT1 sparse", validate_pair(0x00000040u, 0x000000F0u, err, sizeof err) == 0);
    CHECK("MRT0 and MRT1", validate_pair(0x00000044u, 0x000000FFu, err, sizeof err) == 0);
    CHECK("MRT7", validate_pair(0x40000000u, 0xF0000000u, err, sizeof err) == 0);
    CHECK("sparse MRT2 and MRT5", validate_pair(0x00400400u, 0x00F00F00u, err, sizeof err) == 0);
    CHECK("zero format", validate_pair(0u, 0x0000000Fu, err, sizeof err) != 0);
    CHECK("zero mask", validate_pair(0x00000004u, 0u, err, sizeof err) != 0);
    CHECK("both zero", validate_pair(0u, 0u, err, sizeof err) != 0);
    CHECK("format without matching mask", validate_pair(0x00000040u, 0x0000000Fu, err, sizeof err) != 0);
    CHECK("mask without matching format", validate_pair(0x00000004u, 0x000000F0u, err, sizeof err) != 0);
    CHECK("invalid encoding", validate_pair(0x0000000Au, 0x0000000Fu, err, sizeof err) != 0);
    CHECK("invalid high target encoding", validate_pair(0xA0000000u, 0xF0000000u, err, sizeof err) != 0);
    if (failures) {
        fprintf(stderr, "%d sparse MRT checks failed\n", failures);
        return 1;
    }
    puts("PASS: 12 sparse MRT format/mask checks");
    return 0;
}
