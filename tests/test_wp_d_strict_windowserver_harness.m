#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NVMTL_NATIVE_OK NVMTL_NATIVE_DEVICE_OK
#include "../src/nmplugin/nvmtl_native_objc_bridge.h"
#include "../src/nmplugin/nvmtl_native_resource_bridge.h"
#include "../src/nmplugin/nvmtl_native_device.h"
#undef NVMTL_NATIVE_OK
#include "../src/nmplugin/nvmtl_native_submit_bridge.h"
#ifndef ITEM327_WP_D_INTEGRATION
#include "../src/nmplugin/nvmtl_native_objc_bridge.c"
#endif

typedef struct {
    nvmtl_native_mock_transport mock;
    nvmtl_native_device *device;
    nvmtl_native_transport_ops ops;
} harness_backend;

static unsigned completion_count;
static nvmtl_native_status completion_status;
static uint64_t completion_sequence;

static void completion(void *context, nvmtl_native_status status, uint64_t sequence)
{
    (void)context;
    completion_count++;
    completion_status = status;
    completion_sequence = sequence;
}

static int backend_create(void *opaque, uint32_t port, void **out_backend)
{
    harness_backend *backend = opaque;
    if (!backend || !out_backend || !port) return -1;

    nvmtl_native_device_config config;
    nvmtl_native_device_config_init(&config, backend->ops);
    config.wired_budget_bytes = backend->mock.caps.gtt_bytes;
    config.vram_budget_bytes = backend->mock.caps.vram_bytes;
    config.max_bos = 64u;
    config.max_ib_dwords = 131072u;
    if (nvmtl_native_device_create(&config, &backend->device) != 0) return -1;
    *out_backend = backend;
    return 0;
}

static int backend_caps(void *opaque, void *token, nvmtl_strict_device_caps_t *caps)
{
    harness_backend *backend = opaque;
    (void)token;
    if (!backend || !caps || backend->mock.fail_caps) return -1;

    memset(caps, 0, sizeof *caps);
    caps->vram_bytes = 1u << 20;
    caps->vram_visible_bytes = 1u << 20;
    caps->wired_budget_bytes = 1u << 20;
    caps->max_bo_bytes = 1u << 20;
    caps->max_buffer_length = 1u << 20;
    caps->cu_count = 8u;
    caps->max_texture_layers = 1u;
    caps->max_threadgroup_memory = 32768u;
    caps->max_threads_per_threadgroup[0] = 1024u;
    caps->max_threads_per_threadgroup[1] = 1024u;
    caps->max_threads_per_threadgroup[2] = 64u;
    caps->supports_wave32 = 1u;
    caps->wave32_interlock_active = 1u;
    return 0;
}

static void backend_destroy(void *opaque, void *token)
{
    harness_backend *backend = opaque;
    (void)token;
    if (backend && backend->device) {
        nvmtl_native_device_destroy(backend->device);
        backend->device = NULL;
    }
}

#ifdef ITEM327_WP_D_INTEGRATION
nvmtl_strict_device_ctx_t *wp_d_create_render_context(nvmtl_native_mock_transport **mock,
    int (*submit)(void *, nvmtl_native_queue_kind, uint64_t, uint32_t, uint64_t, uint64_t, uint64_t *))
{
    static harness_backend backend;
    nvmtl_native_mock_init(&backend.mock);
    backend.mock.caps.gtt_bytes = 32u << 20;
    backend.mock.wait_completes_pending = 1;
    backend.ops = nvmtl_native_mock_ops(&backend.mock);
    backend.ops.submit_ib = submit;
    nvmtl_strict_device_factory_t factory = { backend_create, backend_caps, backend_destroy, &backend };
    nvmtl_strict_device_ctx_t *context = NULL;
    if (nvmtl_strict_device_ctx_create(7u, &factory, &context) != 0) return NULL;
    context->device = backend.device;
    *mock = &backend.mock;
    return context;
}
#endif

static void source_guards(void)
{
    NSString *root = [[NSFileManager defaultManager] currentDirectoryPath];
    NSString *path = [root stringByAppendingPathComponent:
        @"src/nmplugin/NVMTLObjects.m"];
    NSString *source = [NSString stringWithContentsOfFile:path
        encoding:NSUTF8StringEncoding error:NULL];
    assert(source);
    assert([source containsString:@"if (_strictResource) { nvmtl_native_resource_release(_strictResource);"]);
    assert([source containsString:@"if (_strictMemOwned && _strictMem) free(_strictMem);"]);
    assert([source containsString:@"nvmtl_native_sync_wait"]);
    assert([source containsString:@"nvmtl_native_sync_signal"]);
    assert([source containsString:@"nvmtl_submit_present_record"]);

    NSRange start = [source rangeOfString:@"if (_cb->_strictSubmitBuffer && s->_strictResource"];
    assert(start.location != NSNotFound);
    NSString *strict_copy = [source substringFromIndex:start.location];
    NSRange end = [strict_copy rangeOfString:@"    if (!_cb->_resources)"];
    assert(end.location != NSNotFound);
    strict_copy = [strict_copy substringToIndex:end.location];
    assert([strict_copy rangeOfString:@"nvmtl_vk_cmd_copy_buffer"].location == NSNotFound);
    assert([source rangeOfString:@"nvmtl_submit_blit_copy_texture"].location != NSNotFound);
}

static void resource_and_heap_lifecycle(nvmtl_strict_device_ctx_t *context)
{
    int status = 0;
    nvmtl_native_resource_info info;
    nvmtl_native_resource *buffer = nvmtl_native_resource_buffer_create(
        context, 4096u, 1u, &status);
    assert(buffer && status == 0);
    uint8_t *bytes = nvmtl_native_resource_contents(buffer);
    assert(bytes);
    memset(bytes, 0x5a, 64u);
    assert(nvmtl_native_resource_did_modify(buffer, 0u, 64u) == 0);
    assert(bytes[0] == 0x5a && bytes[63] == 0x5a);
    assert(nvmtl_native_resource_get(buffer, &info) == 0 && info.gpu_va);
    nvmtl_native_resource_release(buffer);

    const nvmtl_native_texture_desc private_desc = { 16u, 8u, 4u, 256u, 2048u, NVMTL_NATIVE_BO_VRAM };
    nvmtl_native_resource *private_texture = nvmtl_native_resource_texture_create(context, &private_desc, &status);
    assert(private_texture && status == 0);
    assert(nvmtl_native_resource_get(private_texture, &info) == 0 && info.gpu_va && info.size >= 2048u);
    assert(!info.cpu_ptr && !nvmtl_native_resource_contents(private_texture));
    nvmtl_native_resource_release(private_texture);

    NSDictionary *properties = @{
        (id)kIOSurfaceWidth: @16,
        (id)kIOSurfaceHeight: @16,
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfaceBytesPerRow: @64,
        (id)kIOSurfaceAllocSize: @1024
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    assert(surface);
    uint32_t surface_id = IOSurfaceGetID(surface);
    assert(surface_id != 0u);
    nvmtl_native_resource *texture = nvmtl_native_resource_iosurface_create(
        context, surface_id, 1024u, 4096u, 0u, &status);
    assert(texture && nvmtl_native_resource_get(texture, &info) == 0);
    assert(info.gpu_va && info.size >= 1024u);
    nvmtl_native_resource_release(texture);
    CFRelease(surface);

    nvmtl_native_heap_desc desc = { 16384u, 0u, 1u, 0u };
    nvmtl_native_heap_resource *heap = nvmtl_native_heap_create(context, &desc, &status);
    assert(heap);
    nvmtl_native_heap_alloc_info allocation;
    assert(nvmtl_native_heap_alloc(heap, 1024u, 256u, 0u, &allocation) == 0);
    assert(nvmtl_native_heap_free(heap, allocation.allocation_id, 0u) == 0);
    nvmtl_native_heap_release(heap);

    desc.type = 1u;
    heap = nvmtl_native_heap_create(context, &desc, &status);
    assert(heap);
    assert(nvmtl_native_heap_alloc_placement(heap, 0u, 1024u, 256u, 0u,
        &allocation) == 0);
    assert(nvmtl_native_heap_free(heap, allocation.allocation_id, 0u) == 0);
    nvmtl_native_heap_release(heap);
}

static void sync_lifecycle(nvmtl_strict_device_ctx_t *context)
{
    int status = 0;
    nvmtl_native_sync_resource *event = nvmtl_native_event_create(context, 0, &status);
    assert(event && status == 0);
    assert(nvmtl_native_sync_wait(event, 1u, 1000u) != 0);
    assert(nvmtl_native_sync_host_signal(event, 1u) == 0);
    assert(nvmtl_native_sync_wait(event, 1u, 1000u) == 0);
    nvmtl_native_sync_release(event);

    event = nvmtl_native_event_create(context, 1, &status);
    assert(event);
    assert(nvmtl_native_sync_signal(event, 2u) == 0);
    assert(nvmtl_native_sync_wait(event, 2u, 1000u) == 0);
    nvmtl_native_sync_release(event);
}

static void submit_lifecycle(nvmtl_strict_device_ctx_t *context,
                             harness_backend *backend)
{
    nvmtl_native_cmdsched_config config;
    memset(&config, 0, sizeof config);
    nvmtl_submit_queue *queue = NULL;
    assert(nvmtl_submit_queue_create(context, &config, &queue) == 0);
    nvmtl_submit_command_buffer *commands = NULL;
    assert(nvmtl_submit_command_buffer_create(queue, &commands) == 0);
    assert(nvmtl_submit_command_buffer_begin(commands) == 0);

    uint64_t source_handle = 0u;
    uint64_t destination_handle = 0u;
    nvmtl_native_bo_info source_info;
    nvmtl_native_bo_info destination_info;
    assert(nvmtl_native_device_bo_alloc(backend->device, 4096u, 4096u,
        NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_VRAM, &source_handle,
        &source_info) == 0);
    assert(nvmtl_native_device_bo_alloc(backend->device, 4096u, 4096u,
        NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_VRAM, &destination_handle,
        &destination_info) == 0);
    nvmtl_submit_resource source = { source_handle, source_info.gpu_va,
        source_info.size, source_info.cpu_ptr };
    nvmtl_submit_resource destination = { destination_handle, destination_info.gpu_va,
        destination_info.size, destination_info.cpu_ptr };
    assert(nvmtl_submit_blit_fill(commands, &source, 0u, 64u, 0x5au) == 0);
    assert(nvmtl_submit_blit_copy(commands, &source, 0u, &destination, 128u, 64u) == 0);
    uint32_t present_pm4[] = { (3u << 30) | (0x10u << 8), 0u };
    assert(nvmtl_submit_present_record(commands, present_pm4, 2u,
        destination_handle) == 0);

    uint64_t sequence = 0u;
    completion_count = 0u;
    nvmtl_native_status submit_status = nvmtl_submit_command_buffer_commit(
        commands, completion, NULL, &sequence);
    if (submit_status != 0) fprintf(stderr, "submit failed with status %d\n",
        submit_status);
    assert(submit_status == 0);
    assert(nvmtl_submit_command_buffer_wait_completed(commands, 1000000u) == 0);
    assert(completion_count == 1u && completion_status == 0);
    assert(completion_sequence == sequence);
    assert(backend->mock.total_submits == 3u);
    nvmtl_submit_command_buffer_destroy(commands);
    nvmtl_submit_queue_destroy(queue);
    assert(nvmtl_native_device_bo_unref(backend->device, source_handle) == 0);
    assert(nvmtl_native_device_bo_unref(backend->device, destination_handle) == 0);
    assert(backend->mock.live_bos == 0u);

    backend->mock.fail_submit = 1;
    uint64_t failure_handle = 0u;
    nvmtl_native_bo_info failure_info;
    assert(nvmtl_native_device_bo_alloc(backend->device, 4096u, 4096u,
        NVMTL_NATIVE_BO_CPU_MAPPED, &failure_handle, &failure_info) == 0);
    assert(nvmtl_submit_queue_create(context, &config, &queue) == 0);
    assert(nvmtl_submit_command_buffer_create(queue, &commands) == 0);
    assert(nvmtl_submit_command_buffer_begin(commands) == 0);
    assert(nvmtl_submit_present_record(commands, present_pm4, 2u,
        failure_handle) == 0);
    assert(nvmtl_submit_command_buffer_commit(commands, completion, NULL,
        &sequence) != 0);
    nvmtl_submit_command_buffer_destroy(commands);
    nvmtl_submit_queue_destroy(queue);
    backend->mock.fail_submit = 0;
    assert(nvmtl_native_device_bo_unref(backend->device, failure_handle) == 0);
    assert(backend->mock.live_bos == 0u);
}

#ifdef ITEM327_WP_D_INTEGRATION
int wp_d_test_lifecycle(void)
#else
int main(void)
#endif
{
    @autoreleasepool {
        source_guards();
        harness_backend backend = {0};
        nvmtl_native_mock_init(&backend.mock);
        backend.mock.caps.gtt_bytes = 1u << 20;
        backend.mock.caps.max_bos = 64u;
        backend.mock.auto_complete = 1;
        backend.mock.wait_completes_pending = 1;
        backend.ops = nvmtl_native_mock_ops(&backend.mock);
        nvmtl_strict_device_factory_t factory = {
            backend_create, backend_caps, backend_destroy, &backend
        };
        nvmtl_strict_device_ctx_t *context = NULL;
        assert(nvmtl_strict_device_ctx_create(0u, &factory, &context) != 0);
        assert(context == NULL);

        backend.mock.fail_caps = 1;
        assert(nvmtl_strict_device_ctx_create(7u, &factory, &context) != 0);
        assert(context == NULL && backend.mock.live_bos == 0u);
        backend.mock.fail_caps = 0;
        assert(nvmtl_strict_device_ctx_create(7u, &factory, &context) == 0);
        assert(context && backend.mock.live_bos == 0u);
        context->device = backend.device;

        nvmtl_strict_device_caps_t caps;
        assert(nvmtl_strict_device_ctx_get_caps(context, &caps) == 0);
        assert(caps.supports_wave32 == 1u && caps.wave32_interlock_active == 1u);
        assert(setenv("NVMTL_COMPUTE_WAVE_SIZE", "32", 1) == 0);

        resource_and_heap_lifecycle(context);
        assert(backend.mock.live_bos == 0u);
        sync_lifecycle(context);
        assert(backend.mock.live_bos == 0u);
        submit_lifecycle(context, &backend);

        nvmtl_strict_device_ctx_destroy(context);
        nvmtl_native_mock_cleanup(&backend.mock);
        assert(backend.mock.live_bos == 0u);
        puts("test_wp_d_strict_windowserver_harness: PASS");
    }
    return 0;
}
