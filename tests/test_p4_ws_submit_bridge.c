#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "nvmtl_native_submit_bridge.h"

static void test_invalid_inputs(void)
{
    assert(nvmtl_submit_render_draw(NULL, NULL, NULL) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_compute_dispatch(NULL, NULL, NULL) == NVMTL_NATIVE_ERR_UNSUPPORTED);
    assert(nvmtl_submit_blit_sync(NULL, NULL) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_blit_copy_buffer_to_texture(NULL, NULL, 0, 0, 0, NULL, 0, 0, 0, 0, 0, 0, 0, 0, 0) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_blit_copy_texture_to_buffer(NULL, NULL, 0, 0, 0, 0, 0, 0, 0, 0, NULL, 0, 0, 0) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_blit_copy_texture(NULL, NULL, 0, 0, 0, 0, 0, NULL, 0, 0, 0, 0, 0, 0, 0, 0) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_present_iosurface(NULL, NULL, 0, 0, 0, 0) == NVMTL_NATIVE_ERR_INVALID);
}

static void test_wave32_gate(void)
{
    nvmtl_submit_compute_dispatch_desc d = { .grid = { 1, 1, 1 }, .threadgroup = { 1, 1, 1 }, .wave_size = 64 };
    assert(nvmtl_submit_compute_dispatch(NULL, NULL, &d) == NVMTL_NATIVE_ERR_UNSUPPORTED);
}

int main(void)
{
    test_invalid_inputs();
    test_wave32_gate();
    puts("test_p4_ws_submit_bridge: PASS (fail-closed submit bridge API checks)");
    return 0;
}
