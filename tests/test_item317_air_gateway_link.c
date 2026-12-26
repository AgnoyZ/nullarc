/*
 * NullArc - Item 317 standalone gateway C ABI link/import checker.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 */
#include "nvmtl_air_gateway.h"

#include <stdint.h>

int main(void)
{
    if (nullarc_air_gateway_abi_version() != NVMTL_AIR_GATEWAY_ABI_VERSION)
        return 1;
    if (!nullarc_air_gateway_status_str(NVMTL_AIR_GATEWAY_OK))
        return 2;
    if (!nullarc_air_gateway_guard_reason_str(NVMTL_AIR_GATEWAY_GUARD_TYPE))
        return 3;

    const uint8_t bad[4] = {0u, 0u, 0u, 0u};
    nvmtl_air_gateway_result_t res;
    nvmtl_air_gateway_diag_t diag;
    int rc = nullarc_air_gateway_bytes_to_text(bad, sizeof bad,
                                               NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                               "gw_link", NULL, 0u, &res, &diag);
    if (rc != NVMTL_AIR_GATEWAY_ERR_CONTAINER || res.text != NULL || diag.status != rc)
        return 4;
    nullarc_air_gateway_free(&res);

    char key[65];
    if (nullarc_air_gateway_cache_key(bad, sizeof bad, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
                                      "gw_link", 0u, key) != NVMTL_AIR_GATEWAY_OK)
        return 5;
    if (key[0] == 0 || key[64] != 0)
        return 6;
    if (nullarc_air_gateway_cache_key_auto(bad, sizeof bad, 0u, key) !=
        NVMTL_AIR_GATEWAY_OK || key[0] == 0 || key[64] != 0)
        return 7;
    rc = nullarc_air_gateway_bytes_to_text_auto(bad, sizeof bad, 0u, NULL,
                                                NULL, 0u, &res, &diag);
    if (rc != NVMTL_AIR_GATEWAY_ERR_CONTAINER || res.text != NULL ||
        diag.status != rc || res.entry_name[0] != 0)
        return 8;
    nullarc_air_gateway_free(&res);
    return 0;
}
