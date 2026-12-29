#include "nvmtl_native_objc_bridge.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int create_rc;
    int caps_rc;
    unsigned creates;
    unsigned caps_queries;
    unsigned destroys;
} mock_state;

static int mock_create(void *opaque, uint32_t port, void **out_backend)
{
    mock_state *state = opaque;
    state->creates++;
    if (port != 7u || state->create_rc) return -1;
    *out_backend = state;
    return 0;
}

static int mock_query(void *opaque, void *backend, nvmtl_strict_device_caps_t *caps)
{
    mock_state *state = opaque;
    state->caps_queries++;
    assert(backend == state);
    if (state->caps_rc) return -1;
    memset(caps, 0, sizeof(*caps));
    caps->vram_bytes = 8u * 1024u * 1024u * 1024u;
    caps->vram_visible_bytes = caps->vram_bytes;
    caps->max_buffer_length = 1u << 30;
    caps->cu_count = 12u;
    caps->supports_wave32 = 1u;
    caps->wave32_interlock_active = 1u;
    return 0;
}

static void mock_destroy(void *opaque, void *backend)
{
    mock_state *state = opaque;
    assert(backend == state);
    state->destroys++;
}

int main(void)
{
    mock_state state = {0};
    nvmtl_strict_device_factory_t factory = { mock_create, mock_query, mock_destroy, &state };
    nvmtl_strict_device_ctx_t *context = NULL;
    nvmtl_strict_device_caps_t caps;

    assert(nvmtl_strict_device_ctx_create(0u, &factory, &context) != 0);
    assert(context == NULL && state.creates == 0u);
    assert(nvmtl_strict_device_ctx_create(7u, &factory, &context) == 0);
    assert(context != NULL && state.creates == 1u && state.caps_queries == 1u);
    assert(nvmtl_strict_device_ctx_get_caps(context, &caps) == 0);
    assert(caps.cu_count == 12u && caps.wave32_interlock_active == 1u);
    nvmtl_strict_device_ctx_destroy(context);
    assert(state.destroys == 1u);

    state.create_rc = 1;
    assert(nvmtl_strict_device_ctx_create(7u, &factory, &context) != 0);
    assert(context == NULL && state.destroys == 1u);
    state.create_rc = 0;
    state.caps_rc = 1;
    assert(nvmtl_strict_device_ctx_create(7u, &factory, &context) != 0);
    assert(context == NULL && state.destroys == 2u);
    state.caps_rc = 0;
    assert(nvmtl_strict_device_ctx_create(7u, &factory, &context) == 0);
    nvmtl_strict_device_ctx_destroy(context);
    assert(state.destroys == 3u);
    assert(strcmp(nvmtl_strict_air_nir_path(), NVMTL_STRICT_AIR_NIR_SYSTEM_PATH) == 0);
    return 0;
}
