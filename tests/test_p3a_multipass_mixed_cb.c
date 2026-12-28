#include <stdint.h>
#include "nvmtl_native_render_multipass.h"

int main(void)
{
    nvmtl_mp_compute_pass_desc compute = {0};
    nvmtl_mp_blit_pass_desc blit = {0};
    nvmtl_mp_msaa_resolve_desc resolve = {0};
    if (NVMTL_MP_PASS_NONE != 0 || NVMTL_MP_PASS_G1 != 1 || NVMTL_MP_PASS_G2 != 2 ||
        NVMTL_MP_PASS_COMPUTE != 3 || NVMTL_MP_PASS_BLIT != 4)
        return 1;
    if (nvmtl_mp_compute_pass_validate(&compute) == 0 ||
        nvmtl_mp_blit_pass_validate(&blit) == 0 ||
        nvmtl_mp_msaa_resolve_validate(&resolve) == 0)
        return 2;
    return 0;
}
