#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvmtl_native_render_multipass.h"

static int checks;
static int fails;
#define CHECK(x) do { checks++; if (!(x)) { fails++; fprintf(stderr, "FAIL:%d\n", __LINE__); } } while (0)

static const uint32_t nop_ib[] = { 0xC0001000u, 0u };
static int has_event(const uint32_t *ib, uint32_t n, uint32_t event)
{
    for (uint32_t i = 0u; i + 1u < n; i++)
        if ((ib[i] >> 30) == 3u && ((ib[i] >> 8) & 0xFFu) == NVMTL_GFX11_PKT3_EVENT_WRITE && ib[i + 1u] == event) return 1;
    return 0;
}

static void descriptors(void)
{
    nvmtl_mp_resource_range rr[2] = {{0x100000ull, 0x1000ull, 0}, {0x200000ull, 0x1000ull, 1}};
    nvmtl_mp_compute_pass_desc c = {nop_ib, 2u, rr, 2u, 1, 32u};
    CHECK(nvmtl_mp_compute_pass_validate(&c) == 0);
    c.ib = NULL; CHECK(nvmtl_mp_compute_pass_validate(&c) != 0); c.ib = nop_ib;
    c.ib_dwords = 0u; CHECK(nvmtl_mp_compute_pass_validate(&c) != 0); c.ib_dwords = 2u;
    c.requires_wave32 = 1; c.wave_size = 64u; CHECK(nvmtl_mp_compute_pass_validate(&c) != 0); c.wave_size = 32u;
    c.resources = NULL; CHECK(nvmtl_mp_compute_pass_validate(&c) != 0); c.resources = rr;
    rr[0].va = 0u; CHECK(nvmtl_mp_compute_pass_validate(&c) != 0); rr[0].va = 0x100000ull;
    rr[0].is_write = 2; CHECK(nvmtl_mp_compute_pass_validate(&c) != 0); rr[0].is_write = 0;
    nvmtl_mp_blit_pass_desc b = {nop_ib, 2u, 0x100000ull, 0x1000ull, 0x200000ull, 0x1000ull};
    CHECK(nvmtl_mp_blit_pass_validate(&b) == 0); b.src_va++; CHECK(nvmtl_mp_blit_pass_validate(&b) != 0); b.src_va = 0x100000ull;
    b.dst_va = b.src_va; CHECK(nvmtl_mp_blit_pass_validate(&b) != 0); b.dst_va = 0x200000ull; b.src_bytes = 0u; CHECK(nvmtl_mp_blit_pass_validate(&b) != 0); b.src_bytes = 0x1000ull;
    nvmtl_mp_msaa_resolve_desc m = {4u, 1920u, 1080u, NVMTL_MP_FORMAT_RGBA8, NVMTL_MP_FORMAT_BGRA8, 0x100000ull, 0x100000ull, 0x300000ull, 0x100000ull};
    CHECK(nvmtl_mp_msaa_resolve_validate(&m) == 0); m.sample_count = 2u; CHECK(nvmtl_mp_msaa_resolve_validate(&m) != 0); m.sample_count = 4u; m.dst_format = NVMTL_MP_FORMAT_RGBA16F; CHECK(nvmtl_mp_msaa_resolve_validate(&m) != 0);
}

static void barriers(void)
{
    uint32_t storage[256]; nvmtl_gfx11_ib ib; nvmtl_gfx11_ib_init(&ib, storage, 256u);
    nvmtl_mp_transition_desc t = {0};
    t.from_pass_index = 0u; t.to_pass_index = 1u; t.from_kind = NVMTL_MP_PASS_G2; t.to_kind = NVMTL_MP_PASS_COMPUTE;
    t.flush_cb = 1; t.flush_cs = 1; t.gcr_wb = 1; t.gcr_inv = 1;
    CHECK(nvmtl_mp_emit_interpass_barrier(&ib, &t) == 0); CHECK(has_event(storage, (uint32_t)ib.ndw, (NVMTL_GFX11_V_028A90_PS_PARTIAL_FLUSH << 0) | (0u << 8)));
    t.from_kind = NVMTL_MP_PASS_COMPUTE; t.to_kind = NVMTL_MP_PASS_G2; t.cold_state_reset = 1; ib.ndw = 0u;
    CHECK(nvmtl_mp_emit_interpass_barrier(&ib, &t) == 0); CHECK(has_event(storage, (uint32_t)ib.ndw, NVMTL_GFX11_V_028A90_CS_PARTIAL_FLUSH)); CHECK(ib.ndw > 20u);
    nvmtl_gfx11_ib small; nvmtl_gfx11_ib_init(&small, storage, 1u); CHECK(nvmtl_mp_emit_interpass_barrier(&small, &t) != 0 && small.ndw == 0u);
}

int main(void)
{
    descriptors(); barriers();
    printf("test_p3a_multipass_mixed_cb: %s (%d checks)\n", fails ? "FAIL" : "PASS", checks);
    return fails ? 1 : 0;
}
