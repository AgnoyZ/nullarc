#ifndef NVMTL_NATIVE_OBJC_BRIDGE_H
#define NVMTL_NATIVE_OBJC_BRIDGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nvmtl_strict_device_ctx nvmtl_strict_device_ctx_t;
typedef struct nvmtl_native_device nvmtl_native_device;
typedef struct nvmtl_phx_transport nvmtl_phx_transport;
typedef struct nvmtl_phx_iokit_ops nvmtl_phx_iokit_ops;
typedef struct nvmtl_strict_bootstrap_diag_t nvmtl_strict_bootstrap_diag_t;

typedef struct {
    uint64_t vram_bytes;
    uint64_t vram_visible_bytes;
    uint64_t wired_budget_bytes;
    uint64_t max_bo_bytes;
    uint64_t max_buffer_length;
    uint32_t cu_count;
    uint32_t max_texture_layers;
    uint32_t max_threadgroup_memory;
    uint32_t max_threads_per_threadgroup[3];
    uint32_t supports_wave32;
    uint32_t supports_wave64;
    uint32_t wave32_interlock_active;
} nvmtl_strict_device_caps_t;

/* Test injection boundary. A factory owns the returned backend token until destroy.
 * Calls are serialized by the creating thread. A failed caps query is followed by
 * exactly one destroy call when create returned a token. */
typedef struct {
    int (*create)(void *context, uint32_t accelerator_port, void **out_backend);
    int (*query_caps)(void *context, void *backend, nvmtl_strict_device_caps_t *out_caps);
    void (*destroy)(void *context, void *backend);
    void *context;
} nvmtl_strict_device_factory_t;

/* Testable production constructor. The supplied vtable is used only for the
 * transport handshake and native-device construction. The normal factory
 * passes nvmtl_phx_iokit_ops_system(). */
int nvmtl_strict_production_create_with_iokit_ops(
    const nvmtl_phx_iokit_ops *iokit, uint32_t accelerator_port,
    void **out_backend);

/* Creates an owned PhxBringup transport/device, validates ABI 1.12/build 36,
 * and snapshots caps. accelerator_port must be nonzero. hooks==NULL selects the
 * production system factory. Hook contexts and the returned context are caller-
 * thread-affine during create/destroy. The context owns all backend resources. */
int nvmtl_strict_device_ctx_create(uint32_t accelerator_port,
                                   const nvmtl_strict_device_factory_t *hooks,
                                   nvmtl_strict_device_ctx_t **out_context);
void nvmtl_strict_device_ctx_destroy(nvmtl_strict_device_ctx_t *context);
int nvmtl_strict_device_ctx_get_caps(const nvmtl_strict_device_ctx_t *context,
                                     nvmtl_strict_device_caps_t *out_caps);
const nvmtl_native_device *nvmtl_strict_device_ctx_native_device(
    const nvmtl_strict_device_ctx_t *context);
nvmtl_phx_transport *nvmtl_strict_device_ctx_transport(
    const nvmtl_strict_device_ctx_t *context);
const nvmtl_strict_bootstrap_diag_t *nvmtl_strict_device_last_bootstrap_diag(void);

/* WP-C loader path contract. NVMTL_AIR_NIR_DYLIB, when set and nonempty, is
 * returned verbatim. The bundle-relative path supports staged bundles. */
#define NVMTL_STRICT_AIR_NIR_SYSTEM_PATH \
    "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libnullarc_air_nir.dylib"
#define NVMTL_STRICT_AIR_NIR_BUNDLE_PATH \
    "@loader_path/../../../nvmtl/libnullarc_air_nir.dylib"
const char *nvmtl_strict_air_nir_path(void);

#ifdef __cplusplus
}
#endif
#endif
