#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "nvmtl_native_submit_bridge.h"

int main(void)
{
    nvmtl_submit_queue *queue = NULL;
    nvmtl_submit_command_buffer *buffer = NULL;
    assert(nvmtl_submit_queue_create(NULL, NULL, &queue) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_command_buffer_create(NULL, &buffer) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_command_buffer_begin(NULL) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_command_buffer_commit(NULL, NULL, NULL, NULL) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_command_buffer_wait_completed(NULL, 1u) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_command_buffer_record(NULL, NULL) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_encoder_record(NULL, NVMTL_SUBMIT_COMPUTE, NULL, 0u, NULL, 0u, 64u) == NVMTL_NATIVE_ERR_INVALID);
    nvmtl_submit_command_buffer_destroy(NULL);
    nvmtl_submit_queue_destroy(NULL);
    nvmtl_submit_pipeline_destroy(NULL);
    assert(nvmtl_submit_blit_fill(NULL, NULL, 0u, 0u, 0u) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_blit_copy(NULL, NULL, 0u, NULL, 0u, 0u) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_present_record(NULL, NULL, 0u, 0u) == NVMTL_NATIVE_ERR_INVALID);
    printf("test_wpc1_submit_bridge: PASS (9 fail-closed API checks)\n");
    return 0;
}
