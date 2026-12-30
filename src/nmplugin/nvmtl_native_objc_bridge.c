#include "nvmtl_native_objc_bridge.h"

#include <stdlib.h>
#include <string.h>

/* NVMTLDevice.m declares the compute-backend result enum before this C file is
 * included into the strict umbrella. Give the native-device status member a
 * local token so both independently named status domains coexist in one TU. */
#define NVMTL_NATIVE_OK NVMTL_DEVICE_STATUS_OK
#include "nvmtl_native_device.h"
#include "nvmtl_native_phx_transport.h"
#undef NVMTL_NATIVE_OK

#undef NVMTL_NATIVE_OK

struct nvmtl_strict_device_ctx {
    nvmtl_phx_transport *transport;
    nvmtl_native_device *device;
    nvmtl_strict_device_caps_t caps;
    nvmtl_strict_device_factory_t factory;
    void *backend;
};

static _Thread_local nvmtl_strict_bootstrap_diag_t g_strict_bootstrap_diag;

typedef struct {
    nvmtl_phx_transport *transport;
    nvmtl_native_device *device;
} nvmtl_strict_backend;

int nvmtl_strict_production_create_with_iokit_ops(const nvmtl_phx_iokit_ops *system_iokit,
                                                   uint32_t accelerator_port, void **out_backend)
{
    if (!out_backend) return -1;
    *out_backend = NULL;
    nvmtl_strict_backend *backend = calloc(1u, sizeof(*backend));
    if (!backend) return -1;

    if (!system_iokit) { free(backend); return -1; }
    nvmtl_phx_transport_config transport_config;
    nvmtl_phx_transport_config_init(&transport_config, *system_iokit);
    transport_config.allow_system_iokit = 1;
    transport_config.preferred_service_port = (uint64_t)accelerator_port;
    transport_config.bootstrap_diag = &g_strict_bootstrap_diag;
    nvmtl_phx_iokit_system_set_enabled(1);
    if (nvmtl_phx_transport_create(&transport_config, &backend->transport) != 0) {
        nvmtl_phx_iokit_system_set_enabled(0);
        free(backend);
        return -1;
    }

    nvmtl_phxbringup_transport_desc desc;
    nvmtl_native_device_config device_config;
    int create_rc = nvmtl_phx_transport_desc(backend->transport, &desc);
    if (create_rc != 0) {
        g_strict_bootstrap_diag.stage = 17u; g_strict_bootstrap_diag.status = create_rc;
        nvmtl_phx_transport_destroy(backend->transport); nvmtl_phx_iokit_system_set_enabled(0); free(backend); return -1;
    }
    desc.ops = nvmtl_phx_transport_ops(backend->transport);
    create_rc = nvmtl_native_device_config_from_phxbringup(&desc, &device_config);
    if (create_rc != 0) {
        g_strict_bootstrap_diag.stage = 18u; g_strict_bootstrap_diag.status = create_rc;
        nvmtl_phx_transport_destroy(backend->transport); nvmtl_phx_iokit_system_set_enabled(0); free(backend); return -1;
    }
    create_rc = nvmtl_native_device_create(&device_config, &backend->device);
    if (create_rc != 0) {
        g_strict_bootstrap_diag.stage = 19u; g_strict_bootstrap_diag.status = create_rc;
        nvmtl_native_device_destroy(backend->device);
        nvmtl_phx_transport_destroy(backend->transport);
        nvmtl_phx_iokit_system_set_enabled(0);
        free(backend);
        return -1;
    }
    *out_backend = backend;
    return 0;
}

static int nvmtl_strict_production_create(void *context, uint32_t accelerator_port,
                                          void **out_backend)
{
    (void)context;
    return nvmtl_strict_production_create_with_iokit_ops(nvmtl_phx_iokit_ops_system(),
                                                          accelerator_port, out_backend);
}

static int nvmtl_strict_production_query(void *context, void *opaque_backend,
                                         nvmtl_strict_device_caps_t *out_caps)
{
    (void)context;
    nvmtl_strict_backend *backend = opaque_backend;
    if (!backend || !backend->device || !out_caps) return -1;
    nvmtl_native_device_caps native_caps;
    if (nvmtl_native_device_query_caps(backend->device, &native_caps) != 0) return -1;
    memset(out_caps, 0, sizeof(*out_caps));
    out_caps->vram_bytes = native_caps.vram_bytes;
    out_caps->vram_visible_bytes = native_caps.vram_visible_bytes;
    out_caps->wired_budget_bytes = native_caps.wired_budget_bytes;
    out_caps->max_bo_bytes = native_caps.max_bo_bytes;
    out_caps->max_buffer_length = native_caps.max_bo_bytes;
    out_caps->cu_count = native_caps.cu_count;
    out_caps->max_texture_layers = 1u;
    out_caps->max_threadgroup_memory = 0u;
    out_caps->max_threads_per_threadgroup[0] = 1u;
    out_caps->max_threads_per_threadgroup[1] = 1u;
    out_caps->max_threads_per_threadgroup[2] = 1u;
    out_caps->supports_wave32 = native_caps.supports_wave32;
    out_caps->supports_wave64 = native_caps.supports_wave64;
    out_caps->wave32_interlock_active = 1u;
    return 0;
}

static void nvmtl_strict_production_destroy(void *context, void *opaque_backend)
{
    (void)context;
    nvmtl_strict_backend *backend = opaque_backend;
    if (!backend) return;
    nvmtl_native_device_destroy(backend->device);
    nvmtl_phx_transport_destroy(backend->transport);
    nvmtl_phx_iokit_system_set_enabled(0);
    free(backend);
}

static const nvmtl_strict_device_factory_t nvmtl_strict_system_factory = {
    nvmtl_strict_production_create,
    nvmtl_strict_production_query,
    nvmtl_strict_production_destroy,
    NULL
};

int nvmtl_strict_device_ctx_create(uint32_t accelerator_port,
                                   const nvmtl_strict_device_factory_t *hooks,
                                   nvmtl_strict_device_ctx_t **out_context)
{
    memset(&g_strict_bootstrap_diag, 0, sizeof(g_strict_bootstrap_diag));
    g_strict_bootstrap_diag.stage = 10u;
    if (!out_context) { g_strict_bootstrap_diag.status = -1; return -1; }
    *out_context = NULL;
    if (!accelerator_port) { g_strict_bootstrap_diag.stage = 10u; g_strict_bootstrap_diag.status = -1; g_strict_bootstrap_diag.mismatch_mask = 0x2000u; return -1; }
    const nvmtl_strict_device_factory_t *factory = hooks ? hooks : &nvmtl_strict_system_factory;
    if (!factory->create || !factory->query_caps || !factory->destroy) { g_strict_bootstrap_diag.stage = 10u; g_strict_bootstrap_diag.status = -1; g_strict_bootstrap_diag.mismatch_mask = 0x4000u; return -1; }

    nvmtl_strict_device_ctx_t *context = calloc(1u, sizeof(*context));
    if (!context) return -1;
    void *backend = NULL;
    if (factory->create(factory->context, accelerator_port, &backend) != 0 || !backend) {
        if (g_strict_bootstrap_diag.status == 0) { g_strict_bootstrap_diag.stage = 14u; g_strict_bootstrap_diag.status = -1; }
        free(context); return -1;
    }
    if (factory->query_caps(factory->context, backend, &context->caps) != 0) {
        g_strict_bootstrap_diag.stage = 15u; g_strict_bootstrap_diag.status = -1;
        factory->destroy(factory->context, backend); free(context); return -1;
    }
    if (!context->caps.supports_wave32 || !context->caps.wave32_interlock_active) {
        g_strict_bootstrap_diag.stage = 16u; g_strict_bootstrap_diag.status = -1;
        g_strict_bootstrap_diag.observed_wave32 = context->caps.supports_wave32;
        g_strict_bootstrap_diag.wave32_interlock = context->caps.wave32_interlock_active;
        g_strict_bootstrap_diag.mismatch_mask = 0x8000u;
        if (backend) factory->destroy(factory->context, backend);
        free(context);
        return -1;
    }
    if (factory == &nvmtl_strict_system_factory) {
        nvmtl_strict_backend *system_backend = backend;
        context->transport = system_backend->transport;
        context->device = system_backend->device;
    }
    context->factory = *factory;
    context->backend = backend;
    g_strict_bootstrap_diag.status = 0;
    g_strict_bootstrap_diag.kern_return = 0;
    g_strict_bootstrap_diag.observed_wave32 = context->caps.supports_wave32;
    g_strict_bootstrap_diag.wave32_interlock = context->caps.wave32_interlock_active;
    if (g_strict_bootstrap_diag.stage < 10u) g_strict_bootstrap_diag.stage = 20u;
    *out_context = context;
    return 0;
}

void nvmtl_strict_device_ctx_destroy(nvmtl_strict_device_ctx_t *context)
{
    if (!context) return;
    if (context->backend && context->factory.destroy)
        context->factory.destroy(context->factory.context, context->backend);
    free(context);
}

int nvmtl_strict_device_ctx_get_caps(const nvmtl_strict_device_ctx_t *context,
                                     nvmtl_strict_device_caps_t *out_caps)
{
    if (!context || !out_caps) return -1;
    *out_caps = context->caps;
    return 0;
}

const nvmtl_native_device *nvmtl_strict_device_ctx_native_device(
    const nvmtl_strict_device_ctx_t *context)
{
    return context ? context->device : NULL;
}

nvmtl_phx_transport *nvmtl_strict_device_ctx_transport(
    const nvmtl_strict_device_ctx_t *context)
{
    return context ? context->transport : NULL;
}

const char *nvmtl_strict_air_nir_path(void)
{
    const char *override = getenv("NVMTL_AIR_NIR_DYLIB");
    return override && *override ? override : NVMTL_STRICT_AIR_NIR_SYSTEM_PATH;
}

const nvmtl_strict_bootstrap_diag_t *nvmtl_strict_device_last_bootstrap_diag(void)
{
    return &g_strict_bootstrap_diag;
}
