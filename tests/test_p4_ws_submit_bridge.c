#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NVMTL_NATIVE_OK NVMTL_NATIVE_DEVICE_OK
#include "nvmtl_native_device.h"
#include "nvmtl_native_cmdsched.h"
#undef NVMTL_NATIVE_OK
#include "nvmtl_native_submit_bridge.h"
#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_gfx11_render.h"
#include "nvmtl_native_resource_bridge.h"
#include "nvmtl_native_present_iosurface.h"

static unsigned callbacks;
static nvmtl_native_status callback_status;
static uint64_t callback_sequence;
static void completed(void *context, nvmtl_native_status status, uint64_t sequence)
{
    (void)context;
    callback_status = status;
    callback_sequence = sequence;
    callbacks++;
}

static const char compute_ir[] =
    "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
    "define void @p4_kernel(ptr addrspace(1) %0, ptr addrspace(1) %1, i32 %2) {\nentry:\n ret void\n}\n"
    "!air.kernel = !{!5}\n"
    "!0 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.write\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 4, !\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"out\"}\n"
    "!1 = !{i32 1, !\"air.buffer\", !\"air.location_index\", i32 1, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 4, !\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"in\"}\n"
    "!2 = !{i32 2, !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"count\"}\n"
    "!3 = !{!0, !1, !2}\n!4 = !{}\n!5 = !{ptr @p4_kernel, !4, !3}\n";
static const char vertex_ir[] =
    "target datalayout = \"e-p:64:64:64-i1:8:8:8-i8:8:8:8-i16:16:16:16-i32:32:32:32-i64:64:64:64-f32:32:32\"\n"
    "target triple = \"air64-apple-macosx15.0.0\"\ndefine <4 x float> @p4_vs() {\nentry:\n ret <4 x float> zeroinitializer\n}\n"
    "!air.vertex = !{!0}\n!0 = !{ptr @p4_vs, !1, !2}\n!1 = !{!3}\n!2 = !{}\n!3 = !{!\"air.position\", !\"air.arg_type_name\", !\"float4\"}\n";
static const char fragment_ir[] =
    "target datalayout = \"e-p:64:64:64-i1:8:8:8-i8:8:8:8-i16:16:16:16-i32:32:32:32-i64:64:64:64-f32:32:32\"\n"
    "target triple = \"air64-apple-macosx15.0.0\"\ndefine <4 x float> @p4_ps() {\nentry:\n ret <4 x float> zeroinitializer\n}\n"
    "!air.fragment = !{!0}\n!0 = !{ptr @p4_ps, !1, !2}\n!1 = !{!3}\n!2 = !{}\n!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n";

static nvmtl_submit_resource alloc_resource(nvmtl_native_device *device, uint64_t size, uint32_t flags)
{
    nvmtl_submit_resource resource = {0};
    nvmtl_native_bo_info info;
    assert(nvmtl_native_device_bo_alloc(device, size, 4096u, flags, &resource.handle, &info) == (nvmtl_native_status)0);
    resource.gpu_va = info.gpu_va;
    resource.size = info.size;
    resource.cpu_ptr = info.cpu_ptr;
    return resource;
}

static uint64_t handle_for_va(nvmtl_native_device *device, uint64_t gpu_va)
{
    for (uint32_t index = 1u; index <= NVMTL_NATIVE_MOCK_MAX_BOS; index++) {
        for (uint32_t generation = 1u; generation < 1024u; generation++) {
            uint64_t handle = ((uint64_t)generation << 32) | index;
            nvmtl_native_bo_info info;
            if (nvmtl_native_device_bo_get(device, handle, &info) == (nvmtl_native_status)0 &&
                info.gpu_va == gpu_va) return handle;
        }
    }
    assert(!"pipeline ISA handle not found");
    return 0u;
}

static uint32_t *submitted_ib(const nvmtl_native_mock_transport *mock,
                              const nvmtl_native_mock_submit *submit)
{
    const nvmtl_native_mock_bo *bo = NULL;
    for (uint32_t i = 0u; i < NVMTL_NATIVE_MOCK_MAX_BOS; i++) {
        if (mock->bos[i].live && submit->ib_va >= mock->bos[i].gpu_va &&
            submit->ib_va - mock->bos[i].gpu_va < mock->bos[i].size) {
            bo = &mock->bos[i];
            break;
        }
    }
    assert(bo && bo->cpu_ptr);
    uint64_t offset = submit->ib_va - bo->gpu_va;
    assert(offset <= bo->size && (uint64_t)submit->ib_dwords * sizeof(uint32_t) <= bo->size - offset);
    return (uint32_t *)((uint8_t *)bo->cpu_ptr + offset);
}

static void assert_pm4_framed(const uint32_t *ib, uint32_t dwords)
{
    uint32_t pos = 0u;
    while (pos < dwords) {
        assert((ib[pos] >> 30) == 3u);
        uint32_t packet_dwords = 2u + ((ib[pos] >> 16) & 0x3FFFu);
        assert(packet_dwords <= dwords - pos);
        pos += packet_dwords;
    }
    assert(pos == dwords);
}

static int pm4_has_opcode(const uint32_t *ib, uint32_t dwords, uint32_t opcode)
{
    for (uint32_t pos = 0u; pos < dwords;) {
        uint32_t packet_dwords = 2u + ((ib[pos] >> 16) & 0x3FFFu);
        if (((ib[pos] >> 8) & 0xFFu) == opcode) return 1;
        pos += packet_dwords;
    }
    return 0;
}

int main(void)
{
    nvmtl_native_mock_transport mock;
    nvmtl_native_mock_init(&mock);
    nvmtl_native_device_config dc;
    nvmtl_native_device *device = NULL;
    nvmtl_native_device_config_init(&dc, nvmtl_native_mock_ops(&mock));
    dc.wired_budget_bytes = 1u << 24; dc.vram_budget_bytes = 1u << 24;
    assert(nvmtl_native_device_create(&dc, &device) == (nvmtl_native_status)0);
    mock.auto_complete = 0; mock.wait_completes_pending = 1;
    nvmtl_native_cmdsched_config sc = { .ring_slot_count = 16u };
    nvmtl_submit_queue *queue = NULL;
    assert(nvmtl_submit_queue_create_for_device(device, &sc, &queue) == (nvmtl_native_status)0);
    const char *compiler = getenv("NVMTL_AIR_NIR_DYLIB");
    assert(compiler && *compiler);
    nvmtl_submit_pipeline *cp = NULL, *rp = NULL;
    char error[256] = {0};
    nvmtl_submit_pipeline_desc cpd = { .air_ir = compute_ir, .stage = 1u, .workgroup = {1u,1u,1u}, .wave_size = 32u, .descriptor_supported = 1u };
    nvmtl_submit_render_pipeline_desc rpd = { .vertex_air_ir = vertex_ir, .fragment_air_ir = fragment_ir, .color_format = NVMTL_GFX11_RT_RGBA8_UNORM, .descriptor_supported = 1u };
    assert(nvmtl_submit_pipeline_compile(queue, &cpd, &cp, error, sizeof error) == (nvmtl_native_status)0);
    assert(nvmtl_submit_render_pipeline_compile(queue, &rpd, &rp, error, sizeof error) == (nvmtl_native_status)0);
    const uint64_t compute_isa = handle_for_va(device, nvmtl_submit_pipeline_isa_gpuva(cp));
    const uint64_t render_isa = handle_for_va(device, nvmtl_submit_pipeline_isa_gpuva(rp));
    const uint64_t fragment_isa = handle_for_va(device, nvmtl_submit_pipeline_fragment_gpuva(rp));
    nvmtl_submit_resource color = alloc_resource(device, 1u << 20, NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_VRAM);
    nvmtl_submit_resource depth = alloc_resource(device, 1u << 20, NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_VRAM);
    nvmtl_submit_resource src = alloc_resource(device, 1u << 20, NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_VRAM);
    nvmtl_submit_resource tex_src = alloc_resource(device, 4096u, NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_VRAM);
    nvmtl_submit_resource tex_dst = alloc_resource(device, 4096u, NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_VRAM);
    nvmtl_submit_resource dst = alloc_resource(device, 1u << 20, NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_VRAM);
    nvmtl_submit_command_buffer *cb = NULL;
    assert(nvmtl_submit_command_buffer_create(queue, &cb) == (nvmtl_native_status)0);
    assert(nvmtl_submit_command_buffer_begin(cb) == (nvmtl_native_status)0);
    nvmtl_native_bo_info check_info;
    nvmtl_submit_render_draw_desc rd = { .color = color, .color_format = NVMTL_GFX11_RT_RGBA8_UNORM, .width = 64u, .height = 64u, .pitch = 256u };
    nvmtl_gfx11_rt_desc rt = { .gpu_va = color.gpu_va, .width = 64u, .height = 64u, .pitch_bytes = 256u, .format = NVMTL_GFX11_RT_RGBA8_UNORM };
    nvmtl_gfx11_render_draw_desc valid_draw;
    const float rgba[4] = { 0.2f, 0.4f, 0.6f, 1.0f };
    assert(nvmtl_gfx11_init_solid_fullscreen_draw(&valid_draw, &rt, NVMTL_GFX11_BLEND_OPAQUE,
        nvmtl_submit_pipeline_isa_gpuva(rp), nvmtl_submit_pipeline_fragment_gpuva(rp), rgba) == NVMTL_GFX11_RENDER_OK);
    rd.spi_shader_col_format = valid_draw.spi_shader_col_format;
    rd.primitive_type = valid_draw.prim_type;
    rd.vertex_count = valid_draw.vertex_count;
    rd.instance_count = valid_draw.instance_count;
    assert(nvmtl_submit_render_draw(cb, rp, &rd) == (nvmtl_native_status)0);
    assert(nvmtl_native_device_bo_get(device, color.handle, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, render_isa, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, fragment_isa, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    rd.depth_enabled = 1u; rd.depth = depth;
    assert(nvmtl_submit_render_draw(cb, rp, &rd) == (nvmtl_native_status)0);
    assert(nvmtl_native_device_bo_get(device, depth.handle, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, color.handle, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, render_isa, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, fragment_isa, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    uint64_t vas[] = { src.gpu_va, dst.gpu_va }, bos[] = { src.handle, dst.handle };
    nvmtl_submit_compute_dispatch_desc cd = { .grid = {1u,1u,1u}, .threadgroup = {1u,1u,1u}, .wave_size = 32u, .buffer_vas = vas, .buffer_bo_handles = bos, .buffer_count = 2u, .scalar = 7u, .has_scalar = 1u };
    assert(nvmtl_submit_compute_dispatch(cb, cp, &cd) == (nvmtl_native_status)0);
    assert(nvmtl_native_device_bo_get(device, compute_isa, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, src.handle, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, dst.handle, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    nvmtl_submit_resource missing = src; missing.handle = 0u;
    nvmtl_native_blit_texture tex = { .gpu_va = tex_dst.gpu_va, .size_bytes = tex_dst.size, .width = 16u, .height = 16u, .depth = 1u, .array_length = 1u, .mip_levels = 1u, .sample_count = 1u, .bytes_per_row = 256u, .bytes_per_image = 4096u, .format = NVMTL_NBLIT_FMT_RGBA8_UNORM, .type = NVMTL_NBLIT_TEX_TYPE_2D };
    nvmtl_native_blit_texture tex2 = tex; tex2.gpu_va = tex_src.gpu_va; tex2.size_bytes = tex_src.size;
    assert(nvmtl_submit_blit_copy_buffer_to_texture(cb, &src, 0u, 64u, 4096u, &tex, tex_dst.handle, 0u,0u,0u,0u,0u,16u,16u,1u) == (nvmtl_native_status)0);
    assert(nvmtl_submit_blit_copy_texture_to_buffer(cb, &tex, tex_src.handle, 0u,0u,0u,0u,0u,16u,16u,1u, &dst, 0u,64u,4096u) == (nvmtl_native_status)0);
    assert(nvmtl_submit_blit_copy_texture(cb, &tex, 0u,0u,0u,0u,0u,tex_dst.handle, &tex2, 0u,0u,0u,0u,0u,16u,16u,1u,tex_src.handle) == (nvmtl_native_status)0);
    assert(nvmtl_submit_blit_copy_buffer_to_texture(cb, &src,0u,64u,4096u,&tex,0u,0u,0u,0u,0u,0u,16u,16u,1u) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_blit_copy_texture_to_buffer(cb,&tex,0u,0u,0u,0u,0u,0u,16u,16u,1u,&dst,0u,64u,4096u) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_blit_copy_texture(cb,&tex,0u,0u,0u,0u,0u,0u,&tex2,0u,0u,0u,0u,0u,16u,16u,1u,tex_src.handle) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_blit_copy_buffer_to_texture(cb, &src,0u,64u,4096u,&tex,0u,0u,0u,0u,0u,0u,16u,16u,1u) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_blit_copy_texture_to_buffer(cb,&tex,0u,0u,0u,0u,0u,0u,16u,16u,1u,&missing,0u,64u,4096u) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_blit_copy_texture(cb,&tex,0u,0u,0u,0u,0u,0u,&tex2,0u,0u,0u,0u,0u,16u,16u,1u,0x123456u) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_blit_fill(cb, &dst, 0u, 64u, 0x5au) == (nvmtl_native_status)0);
    assert(nvmtl_submit_blit_copy(cb, &src, 0u, &dst, 128u, 64u) == (nvmtl_native_status)0);
    assert(nvmtl_submit_blit_sync(cb, &src) == (nvmtl_native_status)0);
    rd.depth_enabled = 0u; rd.pitch = 128u;
    assert(nvmtl_submit_render_draw(cb, rp, &rd) == NVMTL_NATIVE_ERR_INVALID);
    rd.pitch = 256u; rd.color.size = 100u;
    assert(nvmtl_submit_render_draw(cb, rp, &rd) == NVMTL_NATIVE_ERR_INVALID);
    rd.color.size = color.size;
    cd.wave_size = 64u; assert(nvmtl_submit_compute_dispatch(cb, cp, &cd) == NVMTL_NATIVE_ERR_UNSUPPORTED); cd.wave_size = 32u;
    cd.buffer_count = NVMTL_PM4_MAX_USER_DATA / 2u; cd.has_scalar = 1u;
    assert(nvmtl_submit_compute_dispatch(cb, cp, &cd) == NVMTL_NATIVE_ERR_INVALID);
    cd.buffer_count = 0u; cd.has_scalar = 0u;
    assert(nvmtl_submit_compute_dispatch(cb, cp, &cd) == NVMTL_NATIVE_ERR_INVALID);
    nvmtl_present_desc pd = { .surface_id = 5u, .share_cookie = 9u, .gpu_va = 0u, .width = 64u, .height = 64u, .bytes_per_row = 256u, .length = 16384u, .format = NVMTL_PRESENT_FMT_BGRA8_UNORM, .tiling = NVMTL_PRESENT_TILING_LINEAR };
    assert(nvmtl_submit_present_iosurface(cb,&pd,0xFFFFFFFFu,0x700000u,1u,0) == NVMTL_NATIVE_ERR_INVALID);
    nvmtl_native_bo_info ii; uint64_t iosurface = 0u;
    assert(nvmtl_native_device_bo_import_iosurface(device, 5u, pd.length, 0u, 0u, &iosurface, &ii) == (nvmtl_native_status)0);
    pd.gpu_va = ii.gpu_va;
    nvmtl_present_desc bad_present = pd; bad_present.gpu_va += 256u;
    assert(nvmtl_submit_present_iosurface(cb,&bad_present,iosurface,0x700000u,1u,0) == NVMTL_NATIVE_ERR_INVALID);
    bad_present = pd; bad_present.length += 4096u;
    assert(nvmtl_submit_present_iosurface(cb,&bad_present,iosurface,0x700000u,1u,0) == NVMTL_NATIVE_ERR_INVALID);
    assert(nvmtl_submit_present_iosurface(cb, &pd, iosurface, 0x700000u, 1u, 0) == (nvmtl_native_status)0);
    uint64_t sequence = 0u;
    nvmtl_native_status commit_status = nvmtl_submit_command_buffer_commit(cb, completed, NULL, &sequence);
    if (commit_status != (nvmtl_native_status)0) fprintf(stderr, "commit failed %d after %llu\n", commit_status, (unsigned long long)mock.total_submits);
    assert(commit_status == (nvmtl_native_status)0);
    assert(sequence > 0u && callbacks == 0u);
    assert(mock.total_submits == 10u);
    const nvmtl_native_queue_kind expected_queues[] = { NVMTL_NATIVE_QUEUE_GFX, NVMTL_NATIVE_QUEUE_GFX,
        NVMTL_NATIVE_QUEUE_COMPUTE, NVMTL_NATIVE_QUEUE_GFX, NVMTL_NATIVE_QUEUE_GFX, NVMTL_NATIVE_QUEUE_GFX,
        NVMTL_NATIVE_QUEUE_GFX, NVMTL_NATIVE_QUEUE_GFX, NVMTL_NATIVE_QUEUE_GFX, NVMTL_NATIVE_QUEUE_GFX };
    const uint64_t *expected_bos[10] = {
        (uint64_t[]){color.handle, render_isa, fragment_isa},
        (uint64_t[]){color.handle, depth.handle, render_isa, fragment_isa},
        (uint64_t[]){compute_isa, src.handle, dst.handle},
        (uint64_t[]){src.handle, tex_dst.handle},
        (uint64_t[]){tex_src.handle, dst.handle},
        (uint64_t[]){tex_dst.handle, tex_src.handle},
        (uint64_t[]){dst.handle}, (uint64_t[]){src.handle, dst.handle},
        (uint64_t[]){src.handle}, (uint64_t[]){iosurface}
    };
    const uint32_t expected_bo_count[10] = {3u,4u,3u,2u,2u,2u,1u,2u,1u,1u};
    const uint32_t expected_opcode[10] = {0x2Du,0x2Du,0x15u,0x50u,0x50u,0x46u,0x50u,0x50u,0x58u,0x58u};
    for (uint64_t i = 0; i < mock.total_submits; i++) {
        const nvmtl_native_mock_submit *submit = nvmtl_native_mock_submit_nth(&mock, i);
        assert(submit && submit->queue_kind == expected_queues[i]);
        uint32_t *ib = submitted_ib(&mock, submit);
        assert_pm4_framed(ib, submit->ib_dwords);
        assert(submit->ib_dwords > NVMTL_NATIVE_EOP_FENCE_DWORDS);
        uint32_t user_dwords = submit->ib_dwords - NVMTL_NATIVE_EOP_FENCE_DWORDS;
        assert(user_dwords > 1u && pm4_has_opcode(ib, user_dwords, expected_opcode[i]));
        for (uint32_t j = 0; j < expected_bo_count[i]; j++) {
            assert(expected_bos[i][j] != 0u);
            for (uint32_t k = 0; k < j; k++) assert(expected_bos[i][j] != expected_bos[i][k]);
        }
        if (i == 9u) {
            assert(user_dwords == NVMTL_PRESENT_EPILOGUE_DW_COLOR_ONLY);
            assert(ib[0] != NVMTL_NBLIT_PKT3_HEADER(NVMTL_NBLIT_PKT3_OP_NOP, 0u));
            assert(pm4_has_opcode(ib, user_dwords, 0x58u) && pm4_has_opcode(ib, user_dwords, 0x49u));
        }
    }
    assert(nvmtl_native_device_bo_get(device, iosurface, &check_info) ==
           (nvmtl_native_status)0 && check_info.pin_count == 1u);
    assert(nvmtl_native_mock_complete_up_to(&mock, NVMTL_NATIVE_QUEUE_GFX, 9u) == (nvmtl_native_status)0);
    assert(nvmtl_submit_command_buffer_wait_completed(cb, 1000000u) == (nvmtl_native_status)0);
    assert(callbacks == 1u);
    assert(callback_status == (nvmtl_native_status)0 && callback_sequence == sequence);
    assert(nvmtl_native_device_bo_get(device, src.handle, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, dst.handle, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, color.handle, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, depth.handle, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, tex_src.handle, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, tex_dst.handle, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, iosurface, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, compute_isa, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, render_isa, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    assert(nvmtl_native_device_bo_get(device, fragment_isa, &check_info) == (nvmtl_native_status)0 && check_info.pin_count == 0u);
    for (uint64_t i = 0; i < mock.total_submits; i++) assert(nvmtl_native_mock_submit_nth(&mock, i) != NULL);
    nvmtl_submit_command_buffer_destroy(cb);
    nvmtl_submit_pipeline_destroy(cp); nvmtl_submit_pipeline_destroy(rp);
    nvmtl_submit_queue_destroy(queue); nvmtl_native_device_destroy(device);
    assert(mock.live_bos == 0u); nvmtl_native_mock_cleanup(&mock);
    puts("test_p4_ws_submit_bridge: PASS (mock submit execution and teardown)");
    return 0;
}
