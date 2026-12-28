/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "nvmtl_air_nir_isa_cache.h"
#include "nvmtl_air_nir_fc_encode.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)
uint32_t nvmtl_air_nir_fc_type_bytes(uint32_t type)
{
    if (type == NULLARC_AIR_NIR_FC_TYPE_BOOL) return 1u;
    if (type == NULLARC_AIR_NIR_FC_TYPE_FLOAT) return 4u;
    return 0u;
}

int main(void)
{
    uint8_t fp[32] = {1};
    const char *ir = "!air.kernel = !{!0}\n!0 = !{ptr @main}\n";
    nullarc_air_nir_fc_spec_t specs[2];
    memset(specs, 0xa5, sizeof specs);
    specs[0].index = 2; specs[0].data_type = NULLARC_AIR_NIR_FC_TYPE_FLOAT; specs[0].byte_size = 4;
    specs[1].index = 0; specs[1].data_type = NULLARC_AIR_NIR_FC_TYPE_BOOL; specs[1].byte_size = 1;
    specs[0].value[0] = 0; specs[0].value[1] = 0; specs[0].value[2] = 192; specs[0].value[3] = 63;
    specs[1].value[0] = 1;
    nvmtl_air_nir_cache_id_t id;
    memset(&id, 0, sizeof id);
    id.ll = ir; id.ll_len = strlen(ir); id.abi_version = NVMTL_ISA_ABI_COMPUTE_V1;
    id.stage = NVMTL_ISA_STAGE_CS; id.wave_size = 32; id.fc_specs = specs;
    id.fc_spec_count = 2; id.dylib_fingerprint = fp;
    nvmtl_isa_cache_key_t key_a, key_b;
    CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_a) == NVMTL_ISA_OK);
    nullarc_air_nir_fc_spec_t swap = specs[0]; specs[0] = specs[1]; specs[1] = swap;
    CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_b) == NVMTL_ISA_OK);
    CHECK(memcmp(key_a.bytes, key_b.bytes, sizeof key_a.bytes) == 0);
    specs[1].value[31] ^= 0x5a;
    CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_b) == NVMTL_ISA_OK);
    CHECK(memcmp(key_a.bytes, key_b.bytes, sizeof key_a.bytes) == 0);
    specs[1].value[31] ^= 0x5a;
    for (unsigned i = 0; i < 64u; i++) {
        CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_b) == NVMTL_ISA_OK);
        CHECK(memcmp(key_a.bytes, key_b.bytes, sizeof key_a.bytes) == 0);
    }
    id.entry_name = "other_entry";
    CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_b) == NVMTL_ISA_OK);
    CHECK(memcmp(key_a.bytes, key_b.bytes, sizeof key_a.bytes) != 0);
    id.entry_name = "bad/name";
    CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_b) != NVMTL_ISA_OK);
    id.entry_name = NULL;
    specs[1].data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32;
    specs[1].byte_size = 8u;
    CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_b) == NVMTL_ISA_OK);
    CHECK(memcmp(key_a.bytes, key_b.bytes, sizeof key_a.bytes) != 0);
    specs[1].data_type = NULLARC_AIR_NIR_FC_TYPE_BOOL;
    specs[1].byte_size = 1u;
    specs[0].index = specs[1].index;
    CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_b) != NVMTL_ISA_OK);
    puts(failures ? "p2d_fc_cache_render_closure: FAIL" : "p2d_fc_cache_render_closure: OK");
    return failures ? 1 : 0;
}
