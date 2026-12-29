/* SPDX-License-Identifier: MIT */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "nvmtl_air_decode.h"

static int check_wrapper(size_t payload_size, size_t padding_size,
                         int nonzero_padding, int expect_trailing)
{
    uint8_t bytes[64] = {0};
    const uint32_t header[5] = {
        NVMTL_AIR_DECODE_WRAPPER_MAGIC, 0u, 20u, (uint32_t)payload_size, 0u
    };
    const size_t total = 20u + payload_size + padding_size;
    if (payload_size < 4u || total > sizeof bytes) return 10;
    for (size_t i = 0u; i < 5u; i++) {
        for (size_t j = 0u; j < 4u; j++) {
            bytes[i * 4u + j] = (uint8_t)(header[i] >> (j * 8u));
        }
    }
    bytes[20] = 0x42u;
    bytes[21] = 0x43u;
    bytes[22] = 0xc0u;
    bytes[23] = 0xdeu;
    /* Empty top-level stream terminator plus zero word alignment. */
    bytes[24] = 0u;
    bytes[25] = 0u;
    bytes[26] = 0u;
    bytes[27] = 0u;
    if (nonzero_padding && padding_size != 0u) bytes[total - 1u] = 1u;

    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t error;
    const int rc = nvmtl_air_decode_scan(bytes, total, &info, &error);
    if (expect_trailing && rc != NVMTL_AIR_DECODE_ERR_TRAILING_DATA) return 11;
    if (!expect_trailing && info.container_kind != NVMTL_AIR_DECODE_CONTAINER_WRAPPER) return 12;
    if (!expect_trailing &&
        (info.wrapper_size != payload_size || info.wrapper_offset != 20u ||
         info.stream_offset != 24u || info.stream_size != payload_size - 4u)) return 13;
    return 0;
}

int main(void)
{
    if (check_wrapper(8u, 4u, 0, 0) != 0) return 1;
    if (check_wrapper(4u, 8u, 0, 0) != 0) return 2;
    if (check_wrapper(16u, 12u, 0, 0) != 0) return 3;
    if (check_wrapper(8u, 4u, 1, 1) != 0) return 4;
    if (check_wrapper(4u, 1u, 0, 1) != 0) return 5;
    if (check_wrapper(12u, 16u, 0, 1) != 0) return 6;
    return 0;
}
