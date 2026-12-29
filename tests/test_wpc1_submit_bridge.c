#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NVMTL_NATIVE_OK NVMTL_NATIVE_DEVICE_OK
#include "nvmtl_native_device.h"
#include "nvmtl_native_cmdsched.h"
#undef NVMTL_NATIVE_OK
#include "nvmtl_native_submit_bridge.h"
#include "nvmtl_native_compute.h"

static unsigned completion_count;
static nvmtl_native_status completion_status;
static uint64_t completion_sequence;
static void completion(void *context, nvmtl_native_status status, uint64_t sequence)
{
    (void)context; completion_count++; completion_status = status; completion_sequence = sequence;
}

static const char compute_ir[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "define void @wpc1_kernel(i32 %0) {\nentry:\n  ret void\n}\n"
    "!air.kernel = !{!3}\n!0 = !{i32 0, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"count\"}\n"
    "!1 = !{!0}\n!2 = !{}\n!3 = !{ptr @wpc1_kernel, !2, !1}\n";
static const char vertex_ir[] =
    "target datalayout = \"e-p:64:64:64-i1:8:8:8-i8:8:8:8-i16:16:16:16-i32:32:32:32-i64:64:64:64-f32:32:32\"\n"
    "target triple = \"air64-apple-macosx15.0.0\"\n"
    "define <4 x float> @wpc1_vs() {\nentry:\n  ret <4 x float> zeroinitializer\n}\n"
    "!air.vertex = !{!0}\n!0 = !{ptr @wpc1_vs, !1, !2}\n!1 = !{!3}\n!2 = !{}\n"
    "!3 = !{!\"air.position\", !\"air.arg_type_name\", !\"float4\"}\n";
static const char fragment_ir[] =
    "target datalayout = \"e-p:64:64:64-i1:8:8:8-i8:8:8:8-i16:16:16:16-i32:32:32:32-i64:64:64:64-f32:32:32\"\n"
    "target triple = \"air64-apple-macosx15.0.0\"\n"
    "define <4 x float> @wpc1_ps() {\nentry:\n  ret <4 x float> zeroinitializer\n}\n"
    "!air.fragment = !{!0}\n!0 = !{ptr @wpc1_ps, !1, !2}\n!1 = !{!3}\n!2 = !{}\n"
    "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n";

int main(void)
{
    const char *tmp_base = getenv("TMPDIR");
    if (!tmp_base || !*tmp_base) tmp_base = "/tmp";
    char test_tmp[1024];
    int path_length = snprintf(test_tmp, sizeof test_tmp, "%s", tmp_base);
    assert(path_length > 0 && (size_t)path_length < sizeof test_tmp);
    const char *env_dylib = getenv("NVMTL_AIR_NIR_DYLIB");
    char air_nir_path[1024];
    char missing_air_nir_path[1024];
    char corrupt_path[1024];
    char missing_symbol_source[1024];
    int path_size;
    if (env_dylib && env_dylib[0]) {
        path_size = snprintf(air_nir_path, sizeof air_nir_path, "%s", env_dylib);
    } else {
        path_size = snprintf(air_nir_path, sizeof air_nir_path, "%s/libnullarc_air_nir.dylib", test_tmp);
    }
    assert(path_size > 0 && (size_t)path_size < sizeof air_nir_path);
    path_size = snprintf(missing_air_nir_path, sizeof missing_air_nir_path,
                         "%s/libnullarc_air_nir_nonexistent_%ld.dylib", test_tmp, (long)getpid());
    assert(path_size > 0 && (size_t)path_size < sizeof missing_air_nir_path);
    path_size = snprintf(corrupt_path, sizeof corrupt_path,
                         "%s/libnullarc_air_nir_missing_symbol_%ld.dylib", test_tmp, (long)getpid());
    assert(path_size > 0 && (size_t)path_size < sizeof corrupt_path);
    path_size = snprintf(missing_symbol_source, sizeof missing_symbol_source,
                         "%s/missing_symbol_%ld.c", test_tmp, (long)getpid());
    assert(path_size > 0 && (size_t)path_size < sizeof missing_symbol_source);
    assert(unlink(missing_air_nir_path) == 0 || errno == ENOENT);
    assert(unlink(corrupt_path) == 0 || errno == ENOENT);
    assert(unlink(missing_symbol_source) == 0 || errno == ENOENT);
    assert(nvmtl_submit_queue_create(NULL, NULL, NULL) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_command_buffer_create(NULL, NULL) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_command_buffer_begin(NULL) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_command_buffer_commit(NULL, NULL, NULL, NULL) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_command_buffer_wait_completed(NULL, 1u) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_blit_fill(NULL, NULL, 0u, 0u, 0u) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_blit_copy(NULL, NULL, 0u, NULL, 0u, 0u) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_present_record(NULL, NULL, 0u, 0u) == NVMTL_NATIVE_ERR_INVALID);
    nvmtl_submit_queue_destroy(NULL);
    nvmtl_submit_command_buffer_destroy(NULL);
    nvmtl_submit_pipeline_destroy(NULL);

    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);
    nvmtl_native_device_config device_config;
    nvmtl_native_device *device = NULL;
    nvmtl_native_device_config_init(&device_config, nvmtl_native_mock_ops(&mock));
    device_config.wired_budget_bytes = 1u << 20;
    device_config.vram_budget_bytes = 1u << 20;
    assert(nvmtl_native_device_create(&device_config, &device) == (nvmtl_native_status)0);
    mock.auto_complete = 1;
    mock.wait_completes_pending = 1;
    nvmtl_native_cmdsched_config scheduler_config;
    memset(&scheduler_config, 0, sizeof scheduler_config);
    nvmtl_submit_queue *queue = NULL;
    assert(nvmtl_submit_queue_create_for_device(device, &scheduler_config, &queue) == (nvmtl_native_status)0);
    char compile_error[256] = {0};
    assert(setenv("NVMTL_AIR_NIR_DYLIB", air_nir_path, 1) == 0);
    nvmtl_air_nir_loader_reset();
    nvmtl_submit_pipeline_desc invalid_pipeline = { .air_ir = compute_ir, .stage = 1u,
        .workgroup = { 1u, 1u, 1u }, .wave_size = 64u, .descriptor_supported = 1u };
    assert(nvmtl_submit_pipeline_compile(queue, &invalid_pipeline, NULL, compile_error, sizeof compile_error) == NVMTL_NATIVE_ERR_UNSUPPORTED);
    assert(setenv("NVMTL_AIR_NIR_DYLIB", missing_air_nir_path, 1) == 0);
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_strict_selection_push();
    nvmtl_air_nir_opts missing_opts = { .stage = 1u, .wave_size = 32u, .tg = { 1u, 1u, 1u } };
    nvmtl_air_nir_compiled missing_result;
    assert(nvmtl_air_nir_compile(compute_ir, &missing_opts, &missing_result, compile_error, sizeof compile_error) == NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_strict_selection_pop();
    FILE *fake = fopen(missing_symbol_source, "w");
    assert(fake);
    fputs("#include \"nvmtl_air_nir_abi.h\"\n"
          "uint32_t nullarc_air_nir_abi_version(void){return 1;}\n"
          "int nullarc_air_nir_compile(const char*a,const nullarc_air_nir_opts*b,nullarc_air_nir_result*c){(void)a;(void)b;(void)c;return -1;}\n"
          "void nullarc_air_nir_result_free(nullarc_air_nir_result*a){(void)a;}\n"
          "uint32_t nullarc_air_nir_graphics_abi_version(void){return 2;}\n"
          "int nullarc_air_nir_compile_graphics(const char*a,const nullarc_air_nir_graphics_opts_t*b,nullarc_air_nir_graphics_result_t*c){(void)a;(void)b;(void)c;return -1;}\n", fake);
    assert(fclose(fake) == 0);
    char compile_missing_symbol[2300];
    int compile_command_length = snprintf(compile_missing_symbol, sizeof compile_missing_symbol,
        "/usr/bin/clang -dynamiclib -Isrc/nmplugin '%s' -o '%s'", missing_symbol_source, corrupt_path);
    assert(compile_command_length > 0 && (size_t)compile_command_length < sizeof compile_missing_symbol);
    assert(system(compile_missing_symbol) == 0);
    assert(setenv("NVMTL_AIR_NIR_DYLIB", corrupt_path, 1) == 0);
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_strict_selection_push();
    nvmtl_air_nir_graphics_opts missing_gfx_opts = { .stage = NULLARC_AIR_NIR_STAGE_VERTEX, .wave_size = 32u };
    nullarc_air_nir_graphics_result_t missing_gfx_result;
    assert(nvmtl_air_nir_compile_graphics(vertex_ir, &missing_gfx_opts, &missing_gfx_result, compile_error, sizeof compile_error) == NVMTL_AIR_NIR_ERR_ABI);
    nvmtl_air_nir_strict_selection_pop();
    assert(setenv("NVMTL_AIR_NIR_DYLIB", air_nir_path, 1) == 0);
    nvmtl_air_nir_loader_reset();
    nvmtl_submit_pipeline_desc compute_desc = { .air_ir = compute_ir, .stage = 1u,
        .workgroup = { 1u, 1u, 1u }, .wave_size = 32u, .descriptor_supported = 1u };
    nvmtl_submit_pipeline *compute_pipeline = NULL;
    nvmtl_native_status pipeline_status = nvmtl_submit_pipeline_compile(queue, &compute_desc, &compute_pipeline, compile_error, sizeof compile_error);
    if (pipeline_status != (nvmtl_native_status)0) fprintf(stderr, "compute pipeline status=%d error=%s\n", pipeline_status, compile_error);
    assert(pipeline_status == (nvmtl_native_status)0);
    assert(compute_pipeline && nvmtl_submit_pipeline_isa_gpuva(compute_pipeline) != 0u);
    nvmtl_submit_render_pipeline_desc render_desc = { .vertex_air_ir = vertex_ir, .fragment_air_ir = fragment_ir,
        .color_format = 1u, .descriptor_supported = 1u };
    nvmtl_submit_pipeline *render_pipeline = NULL;
    nvmtl_native_status render_status = nvmtl_submit_render_pipeline_compile(queue, &render_desc, &render_pipeline, compile_error, sizeof compile_error);
    if (render_status != (nvmtl_native_status)0) fprintf(stderr, "render pipeline status=%d error=%s\n", render_status, compile_error);
    assert(render_status == (nvmtl_native_status)0);
    assert(render_pipeline && nvmtl_submit_pipeline_fragment_gpuva(render_pipeline) != 0u);
    nvmtl_submit_command_buffer *commands = NULL;
    assert(nvmtl_submit_command_buffer_create(queue, &commands) == (nvmtl_native_status)0);
    assert(nvmtl_submit_command_buffer_begin(commands) == (nvmtl_native_status)0);
    uint64_t data_bo = 0u;
    nvmtl_native_bo_info data_info;
    assert(nvmtl_native_device_bo_alloc(device, 4096u, 4096u, NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_VRAM,
                                        &data_bo, &data_info) == (nvmtl_native_status)0);
    nvmtl_submit_resource data = { .handle = data_bo, .gpu_va = data_info.gpu_va,
                                   .size = data_info.size, .cpu_ptr = data_info.cpu_ptr };
    assert(nvmtl_submit_blit_fill(commands, &data, 0u, 64u, 0x5au) == (nvmtl_native_status)0);
    assert(nvmtl_submit_blit_copy(commands, &data, 0u, &data, 128u, 64u) == (nvmtl_native_status)0);
    uint32_t ib[] = { (3u << 30) | (0x10u << 8), 0u };
    assert(nvmtl_submit_encoder_record(commands, NVMTL_SUBMIT_COMPUTE, ib, 1u, NULL, 0u, 64u) == NVMTL_NATIVE_ERR_UNSUPPORTED);
    nvmtl_submit_operation dispatch = { .operation_kind = NVMTL_SUBMIT_COMPUTE, .kind = NVMTL_NATIVE_QUEUE_COMPUTE,
        .pm4 = ib, .pm4_dwords = 2u, .wave_size = 32u, .threads_per_group = 32u, .grid = { 1u, 1u, 1u } };
    assert(nvmtl_submit_command_buffer_record(commands, &dispatch) == (nvmtl_native_status)0);
    nvmtl_submit_operation render = { .operation_kind = NVMTL_SUBMIT_RENDER, .kind = NVMTL_NATIVE_QUEUE_GFX,
        .pm4 = ib, .pm4_dwords = 2u };
    nvmtl_submit_operation present = { .operation_kind = NVMTL_SUBMIT_PRESENT, .kind = NVMTL_NATIVE_QUEUE_GFX,
        .pm4 = ib, .pm4_dwords = 2u };
    assert(nvmtl_submit_command_buffer_record(commands, &render) == (nvmtl_native_status)0);
    assert(nvmtl_submit_command_buffer_record(commands, &present) == (nvmtl_native_status)0);
    uint64_t sequence = 0u;
    nvmtl_native_status command_status = nvmtl_submit_command_buffer_commit(commands, completion, NULL, &sequence);
    if (command_status != (nvmtl_native_status)0) fprintf(stderr, "command status=%d\n", command_status);
    assert(command_status == (nvmtl_native_status)0);
    assert(mock.total_submits == 5u && sequence == 4u);
    assert(nvmtl_native_mock_submit_nth(&mock, 0u)->queue_kind == NVMTL_NATIVE_QUEUE_GFX);
    assert(nvmtl_native_mock_submit_nth(&mock, 1u)->queue_kind == NVMTL_NATIVE_QUEUE_GFX);
    assert(nvmtl_native_mock_submit_nth(&mock, 2u)->queue_kind == NVMTL_NATIVE_QUEUE_COMPUTE);
    assert(nvmtl_native_mock_submit_nth(&mock, 3u)->queue_kind == NVMTL_NATIVE_QUEUE_GFX);
    assert(nvmtl_native_mock_submit_nth(&mock, 4u)->queue_kind == NVMTL_NATIVE_QUEUE_GFX);
    assert(nvmtl_native_mock_complete_up_to(&mock, NVMTL_NATIVE_QUEUE_GFX, 3u) == (nvmtl_native_status)0);
    assert(nvmtl_submit_command_buffer_wait_completed(commands, 1000000u) == (nvmtl_native_status)0);
    assert(completion_count == 1u && completion_status == (nvmtl_native_status)0 && completion_sequence == sequence);
    nvmtl_submit_command_buffer_destroy(commands);
    nvmtl_submit_pipeline_destroy(compute_pipeline);
    nvmtl_submit_pipeline_destroy(render_pipeline);
    nvmtl_submit_queue_destroy(queue);
    nvmtl_native_device_destroy(device);
    assert(mock.live_bos == 0u);
    nvmtl_native_mock_cleanup(&mock);
    assert(mock.live_bos == 0u);
    assert(unlink(missing_symbol_source) == 0);
    assert(unlink(corrupt_path) == 0);
    puts("test_wpc1_submit_bridge: PASS (compute/render AIR pipelines, Wave64 rejection, ordered mock submit, callback, zero BO leaks)");
    return 0;
}
