/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * test_native_iosurface_vmidb_shadowdiff.c - Wave 7A / P10-3a (Item 198):
 * Comprehensive offline ASan/UBSan test suite covering:
 *   1. Real PhxBringup selector-23 (SURF_SHARE IMPORT + GEMVA MAP + SURF_SHARE RELEASE)
 *      through nvmtl_native_phx_transport.c (borrowed & owned fake-kext simulator) +
 *      nvmtl_native_iosurface_vmidb.c cache -> G1 runtime capture & submit:
 *        - Linear IOSurface color0 & frag texture obtain real VMID-B VAs (NO_VMIDB_VA gone)
 *        - Cache hits avoid duplicate selector-23 IMPORT calls
 *        - Stale generation/geometry changes retire old BOs cleanly
 *        - LRU eviction frees unpinned BOs; cache full with all pinned fails closed
 *        - Texture dealloc invalidation frees unpinned immediately, defers pinned until
 *          lease release (zero BO leaks on shutdown)
 *        - Non-linear/tiled, plane!=0, zero-size, misaligned pitch, unsupported format,
 *          missing cookie, kernel import failure, bad VA, and VMID-A poison overlap all
 *          fail closed with exact NVMTL_G1_FB_* masks and zero BO leaks
 *        - Multi-thread concurrent acquire/release/invalidate stress under ASan/UBSan
 *   2. Live G1/G2 shadow-diff coordinator (nvmtl_native_render_shadow_diff.c) +
 *      isolated shadow target VA override:
 *        - Default OFF performs zero work and leaves stats untouched
 *        - Identical pixels -> exact match PASS, RADV reference preserved untouched
 *        - 1-ULP delta within tolerance -> within_tolerance PASS
 *        - Mismatched pixel -> accurately reports max_delta, mismatched_pixels, bbox,
 *          and first mismatch (x, y) while preserving RADV output
 *        - Wait failure / readback failure / invalid format -> exact skip counter
 *        - G1 & G2 capture color0 info + shadow VA override fail-closed checks
 *
 * Strictly offline: 0 real IOKit calls, 0 GPU submissions.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nvmtl_log_failure.h"
#include "nvmtl_native_phx_transport.h"
#include "nvmtl_native_iosurface_vmidb.h"
#include "nvmtl_native_render_g1_runtime.h"
#include "nvmtl_native_render_g2_runtime.h"
#include "nvmtl_native_render_shadow_diff.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                                  \
    do {                                                                                  \
        if (cond) {                                                                       \
            g_pass++;                                                                     \
        } else {                                                                          \
            g_fail++;                                                                     \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));             \
        }                                                                                 \
    } while (0)

/* ---- Minimal Stateful Fake PhxBringup Kernel Simulator (ABI v1.12, build 36, selector 23) ---------------------- */

#define SIM_MAX_BOS   256u
#define SIM_MAX_SURFS 64u

typedef struct {
    int      used;
    uint32_t surface_id;
    uint32_t plane;
    uint64_t cookie;
    uint64_t length;
} sim_surf;

typedef struct {
    int      live;
    int      shared;
    uint32_t surface_id;
    uint64_t va;
    uint64_t size;
} sim_bo;

typedef struct {
    pthread_mutex_t lock;
    int      open;
    uint64_t conn;
    int      surfshare_enabled;
    int      fail_import_status;
    int      fail_gemva_rc;
    uint32_t import_calls;
    uint32_t release_calls;
    uint32_t map_calls;
    uint32_t close_calls;
    uint32_t live_shared;
    sim_surf surfs[SIM_MAX_SURFS];
    sim_bo   bos[SIM_MAX_BOS];
} sim_kext;

static void sim_init(sim_kext *k)
{
    memset(k, 0, sizeof *k);
    pthread_mutex_init(&k->lock, NULL);
    k->conn = 0x51A0001ull;
    k->surfshare_enabled = 1;
}

static void sim_destroy(sim_kext *k)
{
    pthread_mutex_destroy(&k->lock);
}

static void sim_reg_surf(sim_kext *k, uint32_t sid, uint64_t cookie, uint64_t length)
{
    pthread_mutex_lock(&k->lock);
    for (uint32_t i = 0; i < SIM_MAX_SURFS; i++) {
        if (k->surfs[i].used && k->surfs[i].surface_id == sid) {
            k->surfs[i].cookie = cookie;
            k->surfs[i].length = length;
            pthread_mutex_unlock(&k->lock);
            return;
        }
    }
    for (uint32_t i = 0; i < SIM_MAX_SURFS; i++) {
        if (!k->surfs[i].used) {
            k->surfs[i].used = 1;
            k->surfs[i].surface_id = sid;
            k->surfs[i].plane = 0u;
            k->surfs[i].cookie = cookie;
            k->surfs[i].length = length;
            break;
        }
    }
    pthread_mutex_unlock(&k->lock);
}

static int sim_open(void *ctx, uint32_t uc_type, uint64_t *out_conn)
{
    sim_kext *k = (sim_kext *)ctx;
    if (!k || uc_type != PHXN_UC_TYPE || !out_conn) return NVMTL_PHX_IO_BAD_ARGUMENT;
    pthread_mutex_lock(&k->lock);
    k->open = 1;
    *out_conn = k->conn;
    pthread_mutex_unlock(&k->lock);
    return 0;
}

static void sim_close(void *ctx, uint64_t conn)
{
    sim_kext *k = (sim_kext *)ctx;
    if (!k) return;
    pthread_mutex_lock(&k->lock);
    if (conn == k->conn) {
        k->open = 0;
        k->close_calls++;
    }
    pthread_mutex_unlock(&k->lock);
}

static int sim_call(void *ctx, uint64_t conn, uint32_t selector, nvmtl_phx_call *c)
{
    sim_kext *k = (sim_kext *)ctx;
    if (!k || !c || conn != k->conn) return NVMTL_PHX_IO_NOT_OPEN;
    pthread_mutex_lock(&k->lock);
    int rc = 0;
    if (selector == PHXN_SEL_HELLO) {
        const uint64_t want = (c->scalar_in_count >= 2u) ? c->scalar_in[1] : 0ull;
        const uint64_t ss = (k->surfshare_enabled && (want & PHXN_HELLO_F_SURFSHARE))
                                ? (uint64_t)PHXN_HELLO_F_SURFSHARE
                                : 0ull;
        c->scalar_out[0] = (uint64_t)PHXN_ABI_VERSION | ((uint64_t)PHXN_ABI_MINOR << 16) | ss;
        c->scalar_out[1] = NVMTL_PHXN_KEXT_BUILD;
        c->scalar_out[2] = PHXN_MAX_IBS;
        c->scalar_out[3] = PHXN_VMID;
        *c->scalar_out_count = 4u;
    } else if (selector == PHXN_SEL_QUERYINFO) {
        struct phxn_info inf;
        memset(&inf, 0, sizeof inf);
        inf.abi_version = PHXN_ABI_VERSION;
        inf.kext_build = NVMTL_PHXN_KEXT_BUILD;
        inf.flags = k->surfshare_enabled ? PHXN_INFO_SURFSHARE : 0u;
        inf.vmid = PHXN_VMID;
        inf.ring_size_dw = 16384u;
        inf.max_ibs = PHXN_MAX_IBS;
        inf.vram_vis_total = 256ull << 20;
        inf.vram_vis_free = 200ull << 20;
        inf.gtt_cap = 2048ull << 20;
        inf.gtt_max_bo = 512ull << 20;
        inf.va_low_first = 0x0000001000000000ull;
        inf.va_low_last  = 0x00000010FFFF0000ull;
        inf.va_high_first = 0xFFFF800000000000ull;
        inf.va_high_last  = 0xFFFF80007FFF0000ull;
        inf.max_bos = PHXN_MAX_BOS;
        inf.fence_slots = PHXN_FENCE_SLOTS;
        inf.reserved[2] = PHXN_ABI_MINOR;
        memcpy(c->struct_out, &inf, sizeof inf);
        *c->struct_out_size = sizeof inf;
    } else if (selector == PHXN_SEL_CTX) {
        struct phxn_ctx in, out;
        memcpy(&in, c->struct_in, sizeof in);
        memset(&out, 0, sizeof out);
        out.op = (in.op == PHX_AMDGPU_CTX_OP_ALLOC_CTX) ? 1u : 0u;
        memcpy(c->struct_out, &out, sizeof out);
        *c->struct_out_size = sizeof out;
    } else if (selector == PHXN_SEL_SURF_SHARE) {
        struct phxn_surf_share in, out;
        memcpy(&in, c->struct_in, sizeof in);
        out = in;
        out.bo_handle = 0u;
        out.cookie = 0ull;
        out.status = NVMTL_PHX_STATUS_BAD_ARGUMENT;
        if (in.op == PHXN_SS_OP_IMPORT) {
            k->import_calls++;
            if (k->fail_import_status != 0) {
                out.status = (uint32_t)k->fail_import_status;
            } else {
                const sim_surf *found = NULL;
                for (uint32_t i = 0; i < SIM_MAX_SURFS; i++) {
                    if (k->surfs[i].used && k->surfs[i].surface_id == in.surfaceID &&
                        k->surfs[i].plane == in.plane && k->surfs[i].cookie == in.cookie) {
                        found = &k->surfs[i];
                        break;
                    }
                }
                if (!found) {
                    out.status = NVMTL_PHX_STATUS_BAD_ARGUMENT;
                } else {
                    uint32_t h = 0u;
                    for (uint32_t i = 1u; i < SIM_MAX_BOS; i++) {
                        if (!k->bos[i].live) { h = i; break; }
                    }
                    if (!h) {
                        out.status = NVMTL_PHX_STATUS_NO_RESOURCES;
                    } else {
                        k->bos[h].live = 1;
                        k->bos[h].shared = 1;
                        k->bos[h].surface_id = in.surfaceID;
                        k->bos[h].size = found->length;
                        k->live_shared++;
                        out.status = NVMTL_PHX_STATUS_OK;
                        out.bo_handle = h;
                        out.offset = 0ull;
                        out.length = found->length;
                    }
                }
            }
        } else if (in.op == PHXN_SS_OP_RELEASE) {
            k->release_calls++;
            const uint32_t h = in.bo_handle;
            if (h > 0u && h < SIM_MAX_BOS && k->bos[h].live && k->bos[h].shared) {
                memset(&k->bos[h], 0, sizeof k->bos[h]);
                if (k->live_shared > 0u) k->live_shared--;
                out.status = NVMTL_PHX_STATUS_OK;
            } else {
                out.status = NVMTL_PHX_STATUS_NOT_FOUND;
            }
        }
        memcpy(c->struct_out, &out, sizeof out);
        *c->struct_out_size = sizeof out;
    } else if (selector == PHXN_SEL_GEMVA) {
        struct phxn_gem_va v;
        memcpy(&v, c->struct_in, sizeof v);
        if (k->fail_gemva_rc) {
            rc = k->fail_gemva_rc;
        } else if (v.operation == PHX_AMDGPU_VA_OP_MAP) {
            k->map_calls++;
            if (v.handle > 0u && v.handle < SIM_MAX_BOS && k->bos[v.handle].live) {
                k->bos[v.handle].va = v.va_address;
            }
        }
    } else {
        rc = NVMTL_PHX_IO_UNSUPPORTED;
    }
    pthread_mutex_unlock(&k->lock);
    return rc;
}

static int sim_map_mem(void *ctx, uint64_t conn, uint32_t mt, void **p, uint64_t *sz)
{
    (void)ctx; (void)conn; (void)mt; (void)p; (void)sz;
    return NVMTL_PHX_IO_UNSUPPORTED;
}

static void sim_unmap_mem(void *ctx, uint64_t conn, uint32_t mt, void *p)
{
    (void)ctx; (void)conn; (void)mt; (void)p;
}

static uint64_t sim_now_ns(void *ctx)
{
    (void)ctx;
    return 1000000ull;
}

static nvmtl_phx_iokit_ops sim_iokit_ops(sim_kext *k)
{
    nvmtl_phx_iokit_ops io;
    memset(&io, 0, sizeof io);
    io.open_service = sim_open;
    io.close_service = sim_close;
    io.call_method = sim_call;
    io.map_memory = sim_map_mem;
    io.unmap_memory = sim_unmap_mem;
    io.monotonic_time_ns = sim_now_ns;
    io.ctx = k;
    return io;
}

/* ---- Minimal Mock Compiler & Submit IO for G1 Runtime Integration ---------------------------------------------- */

static const uint32_t kMockVsIsa[] = {
    NVMTL_G1_NGG_VS_SGPR_PREFIX_DW0,
    0xD3D10000u,
    NVMTL_GFX11_S_ENDPGM
};
static const uint32_t kMockPsIsa[] = {
    0xD3D10000u,
    NVMTL_GFX11_S_ENDPGM
};

static int mock_gfx_compile(const char *air, uint32_t stage, int allow_textures,
                            nvmtl_g1_runtime_compiled_shader *out, void *ctx)
{
    (void)allow_textures; (void)ctx;
    if (!air || !out) return -1;
    memset(out, 0, sizeof *out);
    out->stage = stage;
    out->wave_size = 32u;
    if (stage == 2u) { /* VS */
        out->isa = (uint8_t *)malloc(sizeof kMockVsIsa);
        if (!out->isa) return -1;
        memcpy(out->isa, kMockVsIsa, sizeof kMockVsIsa);
        out->isa_bytes = (uint32_t)sizeof kMockVsIsa;
        out->rsrc1 = 0x082C0003u;
        out->rsrc2 = 0x0000000Du;
        out->rsrc3 = 0x003FFFFFu;
        out->rsrc4 = 0x03800001u;
        out->scratch_bytes_per_wave = 2304u;
        out->user_sgprs = 6u;
        out->spi_vs_out_config = 0u;
        out->spi_shader_pos_format = 4u;
        out->pa_cl_vs_out_cntl = 0u;
        out->vs_param_exports = 1u;
        out->vs_has_attr_ring = 1u;
    } else { /* PS */
        const int textured = strstr(air, "tex") != NULL;
        out->isa = (uint8_t *)malloc(sizeof kMockPsIsa);
        if (!out->isa) return -1;
        memcpy(out->isa, kMockPsIsa, sizeof kMockPsIsa);
        out->isa_bytes = (uint32_t)sizeof kMockPsIsa;
        out->rsrc1 = textured ? 0x022CC001u : 0x002C0001u;
        out->rsrc2 = textured ? 0x00000009u : 0x00000004u;
        out->rsrc3 = 0x007F003Fu;
        out->rsrc4 = textured ? 0x00040000u : 0x00020000u;
        out->scratch_bytes_per_wave = textured ? 1024u : 0u;
        out->user_sgprs = textured ? 4u : 2u;
        out->spi_ps_input_ena = 0x00000002u;
        out->spi_ps_input_addr = 0x00000002u;
        out->spi_ps_in_control = textured ? 0x00008001u : 0x00008000u;
        out->spi_shader_col_format = 4u;
        out->cb_shader_mask = 0x0000000Fu;
        out->spi_baryc_cntl = NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC;
        out->db_shader_control = NVMTL_G1_DB_SHADER_Z_ORDER_EARLY_LATE;
        out->spi_ps_input_cntl_count = textured ? 1u : 0u;
        out->spi_ps_input_cntl[0] = 0u;
        if (textured) {
            out->has_textures = 1u;
            out->n_textures = 1u;
            out->n_samplers = 1u;
        }
    }
    return 0;
}

typedef struct {
    uint32_t submit_calls;
    uint64_t next_isa_va;
} mock_submit_state;

static int mock_reg_isa(void *ctx, const uint32_t *isa, uint32_t dwords, uint64_t *out_va)
{
    (void)isa; (void)dwords;
    mock_submit_state *m = (mock_submit_state *)ctx;
    *out_va = m->next_isa_va;
    m->next_isa_va += 4096ull;
    return 0;
}

static int mock_alloc_scratch(void *ctx, uint32_t bpw, uint32_t waves, uint64_t *out_va, uint32_t *out_bytes)
{
    (void)ctx;
    *out_va = 0x0000000200000000ull;
    *out_bytes = bpw * waves;
    return 0;
}

static int mock_submit_ib(void *ctx, const uint32_t *ib, uint32_t dwords,
                          const uint64_t *pva, const uint64_t *psz, uint32_t np, uint64_t *out_seq)
{
    (void)ib; (void)dwords; (void)pva; (void)psz; (void)np;
    mock_submit_state *m = (mock_submit_state *)ctx;
    m->submit_calls++;
    if (out_seq) *out_seq = 100ull + m->submit_calls;
    return 0;
}

static nvmtl_g1_surface_desc make_linear_iosurf(uint32_t sid, uint32_t gen, uint64_t synthetic_va, uint64_t vmid_a)
{
    nvmtl_g1_surface_desc s;
    memset(&s, 0, sizeof s);
    s.surface_id = sid;
    s.plane = 0u;
    s.generation = gen;
    s.vmid_b_va = synthetic_va; /* deliberately synthetic; runtime must replace with real import VA */
    s.vmid_a_va = vmid_a;
    s.width = 64u;
    s.height = 64u;
    s.row_pitch_bytes = 256u;
    s.alloc_bytes = 16384ull;
    s.mip_count = 1u;
    s.array_length = 1u;
    s.sample_count = 1u;
    s.format = NVMTL_G1_FMT_BGRA8_UNORM;
    s.tiling = NVMTL_G1_TILING_LINEAR_IOSURFACE;
    s.tex_type = NVMTL_G1_TEX_2D;
    s.last_owner = NVMTL_G1_OWNER_RADV;
    s.is_iosurface = 1;
    s.is_display_target = 0;
    s.surfshare_bound = 1;
    return s;
}

/* ---- Test 1: Real Borrowed Transport + Selector-23 Import Cache + G1 Capture/Submit ---------------------------- */

static void test_selector23_import_and_g1_capture(void)
{
    sim_kext k;
    sim_init(&k);
    sim_reg_surf(&k, 101u, 0xCAFE1010ull, 16384ull);
    sim_reg_surf(&k, 102u, 0xCAFE1020ull, 16384ull);

    nvmtl_phx_transport_config cfg;
    nvmtl_phx_transport_config_init(&cfg, sim_iokit_ops(&k));
    nvmtl_phx_transport *tr = NULL;
    CHECK(nvmtl_phx_transport_create_borrowed_with_ops(&cfg, 0ull, &tr) == NVMTL_NATIVE_OK && tr != NULL,
          "borrowed transport created cleanly");
    CHECK(nvmtl_phx_transport_register_surface_cookie(tr, 101u, 0u, 0xCAFE1010ull) == NVMTL_NATIVE_OK,
          "cookie 101 registered");
    CHECK(nvmtl_phx_transport_register_surface_cookie(tr, 102u, 0u, 0xCAFE1020ull) == NVMTL_NATIVE_OK,
          "cookie 102 registered");

    nvmtl_iosurface_vmidb_ops iops;
    memset(&iops, 0, sizeof iops);
    CHECK(nvmtl_phx_iosurface_transport_bind_ops(tr, &iops.bo_import_iosurface, &iops.bo_free, &iops.ctx) == 0,
          "narrow bridge binds selector-23 ops");

    nvmtl_iosurface_vmidb_cache *cache = nvmtl_iosurface_vmidb_cache_create(&iops, 4u);
    CHECK(cache != NULL, "cache created");

    /* Arm G1 runtime gate + mock compiler + selector-23 import cache. */
    nvmtl_g1_runtime_configure("test_probe", "native", "test_probe", NULL, NULL, 1);
    nvmtl_g1_runtime_set_graphics_compiler_hook(mock_gfx_compile, NULL);
    nvmtl_g1_runtime_set_iosurface_vmidb_cache(cache);

    /* Capture 1: linear IOSurface color0 (101) + linear IOSurface frag texture (102). */
    nvmtl_g1_runtime_capture *cap = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);

    nvmtl_g1_color_attachment_desc ca0;
    memset(&ca0, 0, sizeof ca0);
    ca0.surface = make_linear_iosurf(101u, 1u, 0xFFFF800010650000ull, 0x0000000100000000ull);
    ca0.load_action = NVMTL_G1_LOAD_DONT_CARE;
    ca0.store_action = NVMTL_G1_STORE_STORE;
    nvmtl_g1_runtime_capture_set_color0(cap, &ca0);

    nvmtl_g1_surface_desc ftex = make_linear_iosurf(102u, 1u, 0xFFFF800010660000ull, 0x0000000100020000ull);
    nvmtl_g1_runtime_capture_set_frag_texture(cap, 0u, &ftex);

    nvmtl_g1_sampler_desc samp;
    memset(&samp, 0, sizeof samp);
    samp.max_anisotropy = 1u;
    nvmtl_g1_runtime_capture_set_frag_sampler(cap, 0u, &samp);

    nvmtl_g1_viewport vp;
    memset(&vp, 0, sizeof vp);
    vp.width = 64.0f;
    vp.height = 64.0f;
    vp.znear = 0.0f;
    vp.zfar = 1.0f;
    nvmtl_g1_runtime_capture_set_viewport(cap, &vp);

    nvmtl_g1_scissor sc;
    memset(&sc, 0, sizeof sc);
    sc.width = 64u;
    sc.height = 64u;
    nvmtl_g1_runtime_capture_set_scissor(cap, &sc);

    nvmtl_g1_pipeline_desc pipe;
    memset(&pipe, 0, sizeof pipe);
    pipe.archetype = NVMTL_G1_SHADER_TEXTURED_QUAD;
    pipe.wave_size = 32u;
    pipe.blend = NVMTL_G1_BLEND_OPAQUE;
    pipe.color_write_mask = 0xFu;
    nvmtl_g1_runtime_capture_set_pipeline(cap, &pipe, "air:vs", "air:ps-tex");
    nvmtl_g1_runtime_capture_set_vertex_buffer(cap, 0u, 0x0000000300000000ull, 0x0000000100040000ull, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_set_fragment_buffer(cap, 0u, 0x0000000300010000ull, 0x0000000100050000ull, NULL, 4096u, 0u);
    nvmtl_g1_runtime_capture_record_draw(cap, NVMTL_G1_PRIM_TRIANGLE, 0, 0, 3u, 1u, 0ull, 0ull, 0ull, 0ull);
    nvmtl_g1_runtime_capture_end(cap);

    uint64_t rt_va = 0ull;
    CHECK(nvmtl_g1_runtime_capture_color0_info(cap, NULL, NULL, NULL, NULL, NULL, NULL, &rt_va) == 0,
          "color0 info retrieved");
    CHECK(rt_va != 0ull && rt_va != 0xFFFF800010650000ull,
          "linear IOSurface color0 replaced synthetic VA with real selector-23 VMID-B VA");
    CHECK(nvmtl_g1_runtime_capture_iosurface_lease_count(cap) == 2u,
          "capture pinned 2 IOSurface VMID-B leases (color0 + frag tex0)");
    CHECK(k.import_calls == 2u && k.live_shared == 2u && k.map_calls == 2u,
          "selector-23 IMPORT + GEMVA MAP invoked twice");

    /* Submit through nvmtl_g1_runtime_encode_and_submit: must HIT native, zero NO_VMIDB_VA fallback! */
    uint8_t set0_mem[NVMTL_G1_RUNTIME_DEFAULT_SET0_BYTES];
    mock_submit_state ms = { 0u, 0x0000000400000000ull };
    nvmtl_g1_runtime_submit_io io;
    memset(&io, 0, sizeof io);
    io.register_isa = mock_reg_isa;
    io.alloc_scratch = mock_alloc_scratch;
    io.submit_ib = mock_submit_ib;
    io.ctx = &ms;
    io.attr_ring_va = 0xFFFF800001000000ull;
    io.attr_ring_bytes = NVMTL_G1_ATTR_RING_DEFAULT_BYTES;
    io.set0_va = 0xFFFF800002000000ull;
    io.set0_cpu_buf = set0_mem;
    io.set0_cap = sizeof set0_mem;

    nvmtl_g1_runtime_submit_result res;
    CHECK(nvmtl_g1_runtime_encode_and_submit(cap, &io, &res) == 0 && ms.submit_calls == 1u,
          "G1 encode_and_submit succeeded natively with real selector-23 IOSurface VAs");

    nvmtl_g1_runtime_stats g1st;
    nvmtl_g1_runtime_stats_get(&g1st);
    CHECK(g1st.native_render_hits == 1u && g1st.native_render_fallbacks == 0u &&
              g1st.fallback_reason_hist[NVMTL_G1_FB_BIT_NO_VMIDB_VA] == 0u,
          "zero NO_VMIDB_VA fallbacks on linear IOSurface pass");

    /* Capture 2 reuses the exact same surfaces -> cache hits (no additional selector-23 IMPORTs). */
    nvmtl_g1_runtime_capture *cap2 = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(cap2, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g1_runtime_capture_set_color0(cap2, &ca0);
    nvmtl_g1_runtime_capture_set_frag_texture(cap2, 0u, &ftex);
    nvmtl_g1_runtime_capture_end(cap2);

    uint64_t rt_va2 = 0ull;
    CHECK(nvmtl_g1_runtime_capture_color0_info(cap2, NULL, NULL, NULL, NULL, NULL, NULL, &rt_va2) == 0 &&
              rt_va2 == rt_va,
          "second capture hit cache and reused exact same VMID-B VA");
    CHECK(k.import_calls == 2u, "cache hit issued zero extra selector-23 IMPORT calls");

    nvmtl_iosurface_vmidb_stats cst;
    nvmtl_iosurface_vmidb_stats_get(cache, &cst);
    CHECK(cst.cache_hits == 2u && cst.imports_ok == 2u && cst.live_entries == 2u && cst.pinned_entries == 2u,
          "cache telemetry tracks 2 hits, 2 imports, 2 live pinned entries");

    /* Destroy captures -> refcounts drop to 0, entries remain cached until invalidation/eviction/teardown. */
    nvmtl_g1_runtime_capture_destroy(cap);
    nvmtl_g1_runtime_capture_destroy(cap2);
    nvmtl_iosurface_vmidb_stats_get(cache, &cst);
    CHECK(cst.live_entries == 2u && cst.pinned_entries == 0u, "unpinned entries stay cached");

    /* Texture dealloc invalidation frees immediately when unpinned. */
    CHECK(nvmtl_iosurface_vmidb_invalidate_surface(cache, 101u, 0u) == 1u, "invalidate 101 affected 1 slot");
    CHECK(k.release_calls == 1u && k.live_shared == 1u, "invalidate freed 101 via selector-23 RELEASE");

    /* Teardown cleans up remaining BO; borrowed transport must NOT close the borrowed connection. */
    nvmtl_g1_runtime_set_iosurface_vmidb_cache(NULL);
    nvmtl_iosurface_vmidb_cache_destroy(cache);
    CHECK(k.release_calls == 2u && k.live_shared == 0u, "cache destroy freed all remaining BOs (0 leaks)");
    nvmtl_phx_transport_destroy(tr);
    CHECK(k.close_calls == 0u, "borrowed transport never closed owner connection");

    nvmtl_g1_runtime_set_graphics_compiler_hook(NULL, NULL);
    nvmtl_g1_runtime_configure(NULL, NULL, NULL, NULL, NULL, 1);
    sim_destroy(&k);
}

/* ---- Wave 8A / W8-N2: G2 IOSurface Color Attachment Resolution & Shadow-Diff Override ------------------------ */

static void test_g2_iosurface_color_attachment_and_shadow_override(void)
{
    sim_kext k;
    sim_init(&k);
    sim_reg_surf(&k, 201u, 0xCAFE2010ull, 16384ull);
    sim_reg_surf(&k, 202u, 0xCAFE2020ull, 16384ull);

    nvmtl_phx_transport_config cfg;
    nvmtl_phx_transport_config_init(&cfg, sim_iokit_ops(&k));
    nvmtl_phx_transport *tr = NULL;
    CHECK(nvmtl_phx_transport_create_borrowed_with_ops(&cfg, 0ull, &tr) == NVMTL_NATIVE_OK && tr != NULL,
          "G2 test borrowed transport created");
    CHECK(nvmtl_phx_transport_register_surface_cookie(tr, 201u, 0u, 0xCAFE2010ull) == NVMTL_NATIVE_OK,
          "G2 cookie 201 registered");

    nvmtl_iosurface_vmidb_ops iops;
    memset(&iops, 0, sizeof iops);
    CHECK(nvmtl_phx_iosurface_transport_bind_ops(tr, &iops.bo_import_iosurface, &iops.bo_free, &iops.ctx) == 0,
          "G2 selector-23 ops bound");
    nvmtl_iosurface_vmidb_cache *cache = nvmtl_iosurface_vmidb_cache_create(&iops, 4u);
    CHECK(cache != NULL, "G2 cache created");
    nvmtl_g2_runtime_set_iosurface_vmidb_cache(cache);

    nvmtl_g2_runtime_capture *cap = nvmtl_g2_runtime_capture_create();
    CHECK(cap != NULL, "G2 capture created");
    nvmtl_g2_runtime_capture_set_pass_info(cap, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);

    nvmtl_g2_runtime_color_attachment ca;
    memset(&ca, 0, sizeof ca);
    ca.width = 64u;
    ca.height = 64u;
    ca.pitch_bytes = 256u;
    ca.format = NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM;
    ca.sample_count = 1u;
    ca.load_action = NVMTL_G2_MTL_LOAD_DONT_CARE;
    ca.store_action = NVMTL_G2_MTL_STORE_STORE;
    ca.is_iosurface = 1;
    ca.iosurf = make_linear_iosurf(201u, 1u, 0xFFFF800010700000ull, 0x0000000100000000ull);
    nvmtl_g2_runtime_capture_set_color_attachment(cap, 0u, &ca);

    CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap) == NVMTL_G2_FB_NONE,
          "linear IOSurface G2 color0 resolves without ineligibility");
    uint32_t w = 0u, h = 0u, pitch = 0u, fmt = 0u, load = 0u;
    uint64_t va = 0ull;
    void *nb = (void *)(uintptr_t)1;
    CHECK(nvmtl_g2_runtime_capture_color0_info(cap, &w, &h, &pitch, &fmt, &load, &va, &nb) == 0,
          "G2 color0 info retrieved");
    CHECK(w == 64u && h == 64u && pitch == 256u && fmt == NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM,
          "G2 IOSurface color0 geometry preserved");
    CHECK(va != 0ull && va != 0xFFFF800010700000ull && nb == NULL,
          "G2 color0 original VA resolved through selector-23 (synthetic VA never trusted)");
    CHECK(nvmtl_g2_runtime_capture_iosurface_lease_count(cap) == 1u,
          "G2 capture pinned one IOSurface VMID-B lease for color0");
    nvmtl_iosurface_vmidb_cache *lic = NULL;
    nvmtl_iosurface_vmidb_lease lil;
    memset(&lil, 0, sizeof lil);
    CHECK(nvmtl_g2_runtime_capture_iosurface_lease_at(cap, 0u, &lic, &lil) == 0 &&
              lic == cache && lil.gpu_va == va,
          "G2 pinned lease matches resolved color0 VA");
    CHECK(k.import_calls == 1u && k.live_shared == 1u && k.map_calls == 1u,
          "G2 color0 performed one selector-23 IMPORT + GEMVA MAP");

    /* Shadow-diff redirection needs a non-zero original VA; the resolved IOSurface satisfies it. */
    const uint64_t shadow_va = 0x0000001030000000ull;
    CHECK(nvmtl_g2_runtime_capture_override_color0_va(cap, shadow_va, 16384ull) == 0,
          "G2IOSurface-backed color0 accepts shadow VA override");
    uint64_t va_after = 0ull;
    CHECK(nvmtl_g2_runtime_capture_color0_info(cap, NULL, NULL, NULL, NULL, NULL, &va_after, NULL) == 0 &&
              va_after == shadow_va,
          "G2 shadow override redirects resolved IOSurface VA");

    /* Wave 14C fix #1: shadow span / undersized BO / 4x MSAA refusal. */
    {
        uint64_t span = 0ull;
        CHECK(nvmtl_g2_runtime_capture_color0_shadow_span(cap, &span) == 0 && span == 16384ull,
              "W14C G2 1x shadow span = pitch * height = 16384");
        CHECK(nvmtl_g2_runtime_capture_override_color0_va(cap, shadow_va, 16383ull) != 0,
              "W14C G2 shadow override refuses undersized shadow BO");
        nvmtl_g2_runtime_capture *cap_ms = nvmtl_g2_runtime_capture_create();
        CHECK(cap_ms != NULL, "W14C G2 4x MSAA shadow capture created");
        nvmtl_g2_runtime_capture_set_pass_info(cap_ms, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
        nvmtl_g2_runtime_color_attachment ca4 = ca;
        ca4.sample_count = 4u;
        ca4.has_resolve = 1;
        ca4.store_action = NVMTL_G2_MTL_STORE_MULTISAMPLE_RESOLVE;
        nvmtl_g2_runtime_capture_set_color_attachment(cap_ms, 0u, &ca4);
        uint64_t span4 = 7ull;
        CHECK(nvmtl_g2_runtime_capture_color0_shadow_span(cap_ms, &span4) != 0 && span4 == 7ull,
              "W14C G2 4x MSAA/resolve color0 has no shadow span");
        CHECK(nvmtl_g2_runtime_capture_override_color0_va(cap_ms, shadow_va, 65536ull) != 0,
              "W14C G2 shadow override refuses 4x MSAA/resolve color0");
        nvmtl_g2_runtime_capture_destroy(cap_ms);
    }

    nvmtl_g2_runtime_capture_destroy(cap);
    nvmtl_iosurface_vmidb_stats st;
    nvmtl_iosurface_vmidb_stats_get(cache, &st);
    CHECK(st.imports_ok == 1u && st.live_entries == 1u && st.pinned_entries == 0u,
          "G2 capture destroy unpinned lease while cache entry remains");

    /* Fail-closed: no selector-23 cache attached -> synthetic VA never accepted. */
    nvmtl_g2_runtime_set_iosurface_vmidb_cache(NULL);
    nvmtl_g2_runtime_capture *cap2 = nvmtl_g2_runtime_capture_create();
    nvmtl_g2_runtime_capture_set_pass_info(cap2, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g2_runtime_capture_set_color_attachment(cap2, 0u, &ca);
    uint64_t bad_va = 0x1234ull;
    CHECK(nvmtl_g2_runtime_capture_color0_info(cap2, NULL, NULL, NULL, NULL, NULL, &bad_va, NULL) == 0 &&
              bad_va == 0ull,
          "G2 IOSurface color0 without import cache fails closed with zero VA");
    CHECK((nvmtl_g2_runtime_capture_ineligible_mask(cap2) & NVMTL_G2_FB_UNSUPPORTED_STATE) != 0u,
          "G2 IOSurface color0 without import cache is ineligible");
    CHECK(nvmtl_g2_runtime_capture_override_color0_va(cap2, shadow_va, 16384ull) != 0,
          "G2 shadow override refuses unresolved IOSurface color0");
    CHECK(nvmtl_g2_runtime_capture_iosurface_lease_count(cap2) == 0u,
          "failed IOSurface resolution pins zero leases");
    nvmtl_g2_runtime_capture_destroy(cap2);

    /* Fail-closed: non-linear tiling and missing share cookie are rejected without leaking leases. */
    nvmtl_g2_runtime_set_iosurface_vmidb_cache(cache);
    nvmtl_g2_runtime_capture *cap3 = nvmtl_g2_runtime_capture_create();
    nvmtl_g2_runtime_capture_set_pass_info(cap3, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g2_runtime_color_attachment tiled = ca;
    tiled.iosurf.tiling = NVMTL_G1_TILING_OPTIMAL_TILED;
    nvmtl_g2_runtime_capture_set_color_attachment(cap3, 0u, &tiled);
    uint64_t tiled_va = 0x1ull;
    CHECK(nvmtl_g2_runtime_capture_color0_info(cap3, NULL, NULL, NULL, NULL, NULL, &tiled_va, NULL) == 0 &&
              tiled_va == 0ull &&
              (nvmtl_g2_runtime_capture_ineligible_mask(cap3) & NVMTL_G2_FB_UNSUPPORTED_STATE) != 0u,
          "non-linear IOSurface G2 color0 fails closed");
    nvmtl_g2_runtime_color_attachment nocookie = ca;
    nocookie.iosurf = make_linear_iosurf(202u, 1u, 0xFFFF800010710000ull, 0x0000000100010000ull);
    nvmtl_g2_runtime_capture_set_color_attachment(cap3, 0u, &nocookie);
    uint64_t nc_va = 0x1ull;
    CHECK(nvmtl_g2_runtime_capture_color0_info(cap3, NULL, NULL, NULL, NULL, NULL, &nc_va, NULL) == 0 &&
              nc_va == 0ull && nvmtl_g2_runtime_capture_iosurface_lease_count(cap3) == 0u,
          "IOSurface G2 color0 without registered cookie fails closed with zero leases");
    /* A second valid attachment still resolves and pins exactly one lease. */
    nvmtl_g2_runtime_capture_set_color_attachment(cap3, 0u, &ca);
    uint64_t ok_va = 0ull;
    CHECK(nvmtl_g2_runtime_capture_color0_info(cap3, NULL, NULL, NULL, NULL, NULL, &ok_va, NULL) == 0 &&
              ok_va == va && nvmtl_g2_runtime_capture_iosurface_lease_count(cap3) == 1u,
          "recovered valid IOSurface G2 color0 resolves via cache hit");
    CHECK(k.import_calls == 1u, "cache hit reused imported IOSurface without another IMPORT");
    nvmtl_g2_runtime_capture_destroy(cap3);

    /* Wave 14 W14-NM1: expanded color formats keep IOSurface VMID-B resolution and shadow-diff[g2]
     * override behavior intact (BGRA8/RGBA8 sRGB, R8, RG8). */
    nvmtl_g2_runtime_capture *cap4 = nvmtl_g2_runtime_capture_create();
    CHECK(cap4 != NULL, "Wave 14 G2 capture created");
    nvmtl_g2_runtime_capture_set_pass_info(cap4, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    {
        static const uint32_t w14_fmts[] = {
            NVMTL_G2_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB,
            NVMTL_G2_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB,
            NVMTL_G2_MTL_PIXEL_FORMAT_R8_UNORM,
            NVMTL_G2_MTL_PIXEL_FORMAT_RG8_UNORM,
        };
        for (size_t i = 0; i < sizeof w14_fmts / sizeof w14_fmts[0]; i++) {
            nvmtl_g2_runtime_color_attachment wf = ca;
            wf.format = w14_fmts[i];
            nvmtl_g2_runtime_capture_set_color_attachment(cap4, 0u, &wf);
            uint32_t wfmt = 0u;
            uint64_t wva = 0ull;
            const uint64_t wshadow = shadow_va + (uint64_t)(i + 1u) * 0x100000ull;
            CHECK(nvmtl_g2_runtime_capture_ineligible_mask(cap4) == NVMTL_G2_FB_NONE,
                  "Wave 14 IOSurface color format remains eligible");
            CHECK(nvmtl_g2_runtime_capture_color0_info(cap4, NULL, NULL, NULL, &wfmt, NULL, &wva, NULL) == 0 &&
                      wfmt == w14_fmts[i] && wva == va,
                  "Wave 14 IOSurface color format resolves through VMID-B cache");
            CHECK(nvmtl_g2_runtime_capture_override_color0_va(cap4, wshadow, 16384ull) == 0,
                  "Wave 14 IOSurface color format accepts shadow-diff[g2] VA override");
            CHECK(nvmtl_g2_runtime_capture_color0_info(cap4, NULL, NULL, NULL, NULL, NULL, &wva, NULL) == 0 &&
                      wva == wshadow,
                  "Wave 14 shadow-diff[g2] override redirects resolved color0 VA");
            CHECK(nvmtl_g2_runtime_capture_override_color0_va(cap4, va, 16384ull) == 0,
                  "Wave 14 shadow-diff[g2] override restored");
        }
    }
    nvmtl_g2_runtime_capture_destroy(cap4);

    nvmtl_g2_runtime_set_iosurface_vmidb_cache(NULL);
    nvmtl_iosurface_vmidb_cache_destroy(cache);
    CHECK(k.live_shared == 0u && k.release_calls == 1u, "G2 IOSurface BOs released with zero leaks");
    nvmtl_phx_transport_destroy(tr);
    CHECK(k.close_calls == 0u, "G2 borrowed transport never closed owner connection");
    sim_destroy(&k);
}

/* ---- Test 2: Fail-Closed Rejection Matrix, Eviction, Stale Gen, Deferred Dealloc, Poison ----------------------- */

typedef struct {
    uint32_t next_h;
    uint64_t next_va;
    uint32_t import_calls;
    uint32_t free_calls;
    uint32_t live_bos;
    int      force_import_err;
    uint64_t force_va;
    int      use_force_va;
} simple_mock_tr;

static int sm_import(void *ctx, uint32_t sid, uint64_t size, uint64_t align, uint32_t flags,
                     uint32_t *out_h, uint64_t *out_va)
{
    (void)sid; (void)size; (void)align; (void)flags;
    simple_mock_tr *m = (simple_mock_tr *)ctx;
    m->import_calls++;
    if (m->force_import_err) return -1;
    *out_h = ++m->next_h;
    *out_va = m->use_force_va ? m->force_va : m->next_va;
    m->next_va += 0x10000ull;
    m->live_bos++;
    return 0;
}

static int sm_free(void *ctx, uint32_t h)
{
    (void)h;
    simple_mock_tr *m = (simple_mock_tr *)ctx;
    m->free_calls++;
    if (m->live_bos > 0u) m->live_bos--;
    return 0;
}

static void test_cache_eviction_and_fail_closed(void)
{
    simple_mock_tr mt;
    memset(&mt, 0, sizeof mt);
    mt.next_va = 0x0000001010000000ull;

    nvmtl_iosurface_vmidb_ops ops = { sm_import, sm_free, &mt };
    nvmtl_iosurface_vmidb_cache *cache = nvmtl_iosurface_vmidb_cache_create(&ops, 2u);
    CHECK(cache != NULL, "2-slot cache created");

    nvmtl_iosurface_vmidb_desc d;
    nvmtl_iosurface_vmidb_lease l1, l2, l3;
    uint64_t fb = 0ull;

    /* Non-linear / tiled rejected before import. */
    nvmtl_g1_surface_desc s = make_linear_iosurf(10u, 1u, 0ull, 0ull);
    s.tiling = NVMTL_G1_TILING_OPTIMAL_TILED;
    nvmtl_iosurface_vmidb_desc_from_g1_surface(&s, &d);
    CHECK(nvmtl_iosurface_vmidb_acquire(cache, &d, &l1, &fb) == NVMTL_IOSURF_VMIDB_ERR_NONLINEAR &&
              (fb & NVMTL_G1_FB_TILED_SURFACE) != 0ull && mt.import_calls == 0u,
          "non-linear surface rejected fail-closed");

    /* Invalid plane != 0 rejected. */
    s = make_linear_iosurf(10u, 1u, 0ull, 0ull);
    s.plane = 1u;
    nvmtl_iosurface_vmidb_desc_from_g1_surface(&s, &d);
    CHECK(nvmtl_iosurface_vmidb_acquire(cache, &d, &l1, &fb) == NVMTL_IOSURF_VMIDB_ERR_UNSUPPORTED_PLANE &&
              mt.import_calls == 0u,
          "plane != 0 rejected fail-closed");

    /* Zero size & misaligned pitch rejected. */
    s = make_linear_iosurf(10u, 1u, 0ull, 0ull);
    s.alloc_bytes = 0ull;
    nvmtl_iosurface_vmidb_desc_from_g1_surface(&s, &d);
    CHECK(nvmtl_iosurface_vmidb_acquire(cache, &d, &l1, &fb) == NVMTL_IOSURF_VMIDB_ERR_BAD_GEOMETRY,
          "zero alloc_bytes rejected");

    s = make_linear_iosurf(10u, 1u, 0ull, 0ull);
    s.row_pitch_bytes = 300u; /* not 256B aligned */
    nvmtl_iosurface_vmidb_desc_from_g1_surface(&s, &d);
    CHECK(nvmtl_iosurface_vmidb_acquire(cache, &d, &l1, &fb) == NVMTL_IOSURF_VMIDB_ERR_BAD_GEOMETRY,
          "unaligned pitch rejected");

    /* Unsupported format rejected. */
    s = make_linear_iosurf(10u, 1u, 0ull, 0ull);
    s.format = NVMTL_G1_FMT_OTHER;
    nvmtl_iosurface_vmidb_desc_from_g1_surface(&s, &d);
    CHECK(nvmtl_iosurface_vmidb_acquire(cache, &d, &l1, &fb) == NVMTL_IOSURF_VMIDB_ERR_UNSUPPORTED_FMT &&
              (fb & NVMTL_G1_FB_UNSUPPORTED_FMT) != 0ull,
          "unsupported format rejected");

    /* Import error -> fail closed with NO_VMIDB_VA and 0 leaks. */
    s = make_linear_iosurf(10u, 1u, 0ull, 0ull);
    nvmtl_iosurface_vmidb_desc_from_g1_surface(&s, &d);
    mt.force_import_err = 1;
    CHECK(nvmtl_iosurface_vmidb_acquire(cache, &d, &l1, &fb) == NVMTL_IOSURF_VMIDB_ERR_IMPORT_FAILED &&
              (fb & NVMTL_G1_FB_NO_VMIDB_VA) != 0ull && mt.live_bos == 0u,
          "transport import failure fails closed");
    mt.force_import_err = 0;

    /* Bad VA (unaligned) -> rolled back immediately with bo_free (0 leaks). */
    mt.use_force_va = 1;
    mt.force_va = 0x0000001010000080ull;
    CHECK(nvmtl_iosurface_vmidb_acquire(cache, &d, &l1, &fb) == NVMTL_IOSURF_VMIDB_ERR_BAD_VA &&
              mt.live_bos == 0u && mt.free_calls == 1u,
          "misaligned imported VA rolled back with zero BO leaks");

    /* VMID-A poison overlap -> rolled back immediately with bo_free (0 leaks). */
    mt.force_va = 0x0000000100000000ull;
    d.vmid_a_va = 0x0000000100001000ull;
    CHECK(nvmtl_iosurface_vmidb_acquire(cache, &d, &l1, &fb) == NVMTL_IOSURF_VMIDB_ERR_VMID_POISON &&
              (fb & NVMTL_G1_FB_VMID_A_POISON) != 0ull && mt.live_bos == 0u && mt.free_calls == 2u,
          "VMID-A overlap rolled back with zero BO leaks");
    mt.use_force_va = 0;
    d.vmid_a_va = 0ull;

    /* Fill both slots (pinned), verify 3rd fails closed with CACHE_FULL. */
    CHECK(nvmtl_iosurface_vmidb_acquire(cache, &d, &l1, &fb) == NVMTL_IOSURF_VMIDB_OK, "acquire sid=10");
    d.surface_id = 11u;
    CHECK(nvmtl_iosurface_vmidb_acquire(cache, &d, &l2, &fb) == NVMTL_IOSURF_VMIDB_OK, "acquire sid=11");
    d.surface_id = 12u;
    CHECK(nvmtl_iosurface_vmidb_acquire(cache, &d, &l3, &fb) == NVMTL_IOSURF_VMIDB_ERR_CACHE_FULL,
          "all pinned -> CACHE_FULL fail closed");

    /* Release l1 (sid=10 now LRU unpinned); acquiring sid=12 must evict sid=10 and free its BO. */
    nvmtl_iosurface_vmidb_release(cache, &l1);
    const uint32_t frees_before = mt.free_calls;
    CHECK(nvmtl_iosurface_vmidb_acquire(cache, &d, &l3, &fb) == NVMTL_IOSURF_VMIDB_OK,
          "sid=12 evicted unpinned LRU sid=10");
    CHECK(mt.free_calls == frees_before + 1u && mt.live_bos == 2u, "evicted BO freed");

    /* Deferred dealloc invalidation: invalidate pinned sid=11, must stay live until l2 releases. */
    CHECK(nvmtl_iosurface_vmidb_invalidate_surface(cache, 11u, 0u) == 1u, "invalidate pinned sid=11");
    CHECK(mt.live_bos == 2u, "pinned sid=11 deferred while lease held");
    nvmtl_iosurface_vmidb_release(cache, &l2);
    CHECK(mt.live_bos == 1u, "deferred sid=11 freed immediately when final lease released");

    /* Generation bump on sid=12 while l3 is held retires old gen and imports new gen. */
    nvmtl_iosurface_vmidb_lease l3_new;
    d.surface_id = 12u;
    d.generation = 2u;
    CHECK(nvmtl_iosurface_vmidb_acquire(cache, &d, &l3_new, &fb) == NVMTL_IOSURF_VMIDB_OK &&
              l3_new.entry_id != l3.entry_id,
          "generation bump imported fresh BO");
    nvmtl_iosurface_vmidb_release(cache, &l3);
    CHECK(mt.live_bos == 1u, "stale generation BO freed when old lease released");
    nvmtl_iosurface_vmidb_release(cache, &l3_new);

    /* Unavailable transport (NULL ops) fails closed with NO_TRANSPORT. */
    nvmtl_iosurface_vmidb_cache *null_cache = nvmtl_iosurface_vmidb_cache_create(NULL, 4u);
    CHECK(nvmtl_iosurface_vmidb_acquire(null_cache, &d, &l1, &fb) == NVMTL_IOSURF_VMIDB_ERR_NO_TRANSPORT &&
              (fb & NVMTL_G1_FB_NO_VMIDB_VA) != 0ull,
          "NULL transport ops fail closed with NO_TRANSPORT");
    nvmtl_iosurface_vmidb_cache_destroy(null_cache);

    char stat_buf[256];
    nvmtl_iosurface_vmidb_stats st;
    nvmtl_iosurface_vmidb_stats_get(cache, &st);
    CHECK(nvmtl_iosurface_vmidb_format_stats(&st, stat_buf, sizeof stat_buf) > 0u &&
              strstr(stat_buf, "evict=1") != NULL,
          "formatted stats include eviction count");

    nvmtl_iosurface_vmidb_cache_destroy(cache);
    CHECK(mt.live_bos == 0u, "zero BO leaks after cache destroy");
}

/* ---- Test 3: Multi-Threaded Cache Contention Under ASan/UBSan -------------------------------------------------- */

typedef struct {
    nvmtl_iosurface_vmidb_cache *cache;
    uint32_t tid;
    uint32_t ok_count;
} mt_worker_arg;

static void *mt_worker(void *arg)
{
    mt_worker_arg *w = (mt_worker_arg *)arg;
    for (uint32_t iter = 0u; iter < 64u; iter++) {
        const uint32_t sid = 200u + ((iter + w->tid) % 6u);
        nvmtl_g1_surface_desc s = make_linear_iosurf(sid, 1u + (iter / 32u), 0ull, 0ull);
        nvmtl_iosurface_vmidb_desc d;
        nvmtl_iosurface_vmidb_desc_from_g1_surface(&s, &d);
        nvmtl_iosurface_vmidb_lease lease;
        if (nvmtl_iosurface_vmidb_acquire(w->cache, &d, &lease, NULL) == NVMTL_IOSURF_VMIDB_OK) {
            w->ok_count++;
            (void)nvmtl_iosurface_vmidb_retain(w->cache, &lease);
            nvmtl_iosurface_vmidb_release(w->cache, &lease);
            nvmtl_iosurface_vmidb_release(w->cache, &lease);
        }
        if ((iter % 15u) == 0u) {
            (void)nvmtl_iosurface_vmidb_invalidate_surface(w->cache, sid, 0u);
        }
    }
    return NULL;
}

static void test_multithread_contention(void)
{
    sim_kext k;
    sim_init(&k);
    for (uint32_t i = 0u; i < 6u; i++) {
        sim_reg_surf(&k, 200u + i, 0xBEEF0000ull + i, 16384ull);
    }
    nvmtl_phx_transport_config cfg;
    nvmtl_phx_transport_config_init(&cfg, sim_iokit_ops(&k));
    nvmtl_phx_transport *tr = NULL;
    CHECK(nvmtl_phx_transport_create_borrowed_with_ops(&cfg, 0ull, &tr) == NVMTL_NATIVE_OK && tr != NULL,
          "mt borrowed transport created");
    for (uint32_t i = 0u; i < 6u; i++) {
        (void)nvmtl_phx_transport_register_surface_cookie(tr, 200u + i, 0u, 0xBEEF0000ull + i);
    }
    nvmtl_iosurface_vmidb_ops iops;
    memset(&iops, 0, sizeof iops);
    (void)nvmtl_phx_iosurface_transport_bind_ops(tr, &iops.bo_import_iosurface, &iops.bo_free, &iops.ctx);
    nvmtl_iosurface_vmidb_cache *cache = nvmtl_iosurface_vmidb_cache_create(&iops, 8u);

    pthread_t th[4];
    mt_worker_arg args[4];
    for (uint32_t t = 0u; t < 4u; t++) {
        args[t].cache = cache;
        args[t].tid = t;
        args[t].ok_count = 0u;
        pthread_create(&th[t], NULL, mt_worker, &args[t]);
    }
    uint32_t total_ok = 0u;
    for (uint32_t t = 0u; t < 4u; t++) {
        pthread_join(th[t], NULL);
        total_ok += args[t].ok_count;
    }
    CHECK(total_ok > 0u, "multi-thread workers completed acquires cleanly");

    nvmtl_iosurface_vmidb_cache_destroy(cache);
    CHECK(k.live_shared == 0u, "multi-thread stress leaked zero shared BOs");
    nvmtl_phx_transport_destroy(tr);
    sim_destroy(&k);
}

/* ---- Test 4: Live Shadow-Diff Coordinator (Exact, 1-ULP Within Tol, Mismatch, Skip, G1/G2 Overrides) ----------- */

typedef struct {
    const uint8_t *nat;
    const uint8_t *ref;
    uint32_t       w, h, pitch;
    size_t         bytes;
    nvmtl_g1_shadow_diff_fmt fmt;
    int            fail_wait;
    int            fail_readback;
    int            cleanup_calls;
} mock_live_diff_ctx;

static int mld_wait(void *ctx)
{
    mock_live_diff_ctx *m = (mock_live_diff_ctx *)ctx;
    return m->fail_wait ? -1 : 0;
}

static int mld_readback(void *ctx, nvmtl_g1_shadow_diff_live_input *io)
{
    mock_live_diff_ctx *m = (mock_live_diff_ctx *)ctx;
    if (m->fail_readback) return -1;
    io->width = m->w;
    io->height = m->h;
    io->row_pitch = m->pitch;
    io->buf_bytes = m->bytes;
    io->format = m->fmt;
    io->native_pixels = m->nat;
    io->ref_pixels = m->ref;
    io->ref_row_pitch = m->pitch;
    io->ref_buf_bytes = m->bytes;
    io->ref_format = m->fmt;
    return 0;
}

static void mld_cleanup(void *ctx)
{
    mock_live_diff_ctx *m = (mock_live_diff_ctx *)ctx;
    m->cleanup_calls++;
}

typedef struct {
    uint32_t count;
    char     last[384];
} diff_log_capture;

static void capture_diff_log(const char *line, void *user)
{
    diff_log_capture *c = (diff_log_capture *)user;
    c->count++;
    snprintf(c->last, sizeof c->last, "%s", line ? line : "");
}

static void test_live_shadow_diff_coordinator(void)
{
    const uint32_t w = 8u, h = 4u, pitch = 256u;
    const size_t bytes = (size_t)pitch * (size_t)h;
    uint8_t *nat = (uint8_t *)calloc(1u, bytes);
    uint8_t *ref = (uint8_t *)calloc(1u, bytes);
    uint8_t *ref_orig = (uint8_t *)calloc(1u, bytes);
    for (uint32_t y = 0u; y < h; y++) {
        for (uint32_t x = 0u; x < w; x++) {
            uint8_t *p = ref + (size_t)y * pitch + (size_t)x * 4u;
            p[0] = (uint8_t)(20u + x * 10u);
            p[1] = (uint8_t)(40u + y * 20u);
            p[2] = 180u;
            p[3] = 255u;
        }
    }
    memcpy(nat, ref, bytes);
    memcpy(ref_orig, ref, bytes);

    diff_log_capture logc;
    memset(&logc, 0, sizeof logc);
    nvmtl_g1_shadow_diff_set_log_sink(capture_diff_log, &logc);
    nvmtl_g1_shadow_diff_set_max_logs(16u);

    mock_live_diff_ctx mctx = { nat, ref, w, h, pitch, bytes, NVMTL_G1_DIFF_FMT_BGRA8, 0, 0, 0 };
    nvmtl_g1_shadow_diff_live_ops lops = { mld_wait, mld_readback, mld_cleanup, &mctx };
    nvmtl_g1_shadow_diff_result res;
    nvmtl_g1_shadow_diff_skip_reason skip = NVMTL_G1_DIFF_SKIP_NONE;

    /* 1. Default OFF: zero work, cleanup still invoked. */
    nvmtl_g1_shadow_diff_configure(NULL, NULL, 1);
    CHECK(nvmtl_g1_shadow_diff_run_live(&lops, NVMTL_G1_DIFF_BACKEND_G1, &res, &skip) == 0 &&
              skip == NVMTL_G1_DIFF_SKIP_DISABLED && mctx.cleanup_calls == 1,
          "disabled shadow-diff skips immediately");

    /* 2. Enabled (tol=1): identical pixels -> exact PASS. */
    nvmtl_g1_shadow_diff_configure("1", "1", 1);
    CHECK(nvmtl_g1_shadow_diff_run_live(&lops, NVMTL_G1_DIFF_BACKEND_G1, &res, &skip) == 1 &&
              res.exact_match == 1 && res.within_tolerance == 1 && res.max_delta == 0u,
          "identical pixels report exact match");
    CHECK(strstr(logc.last, "shadow-diff[g1]: status=exact") != NULL, "log line formatted for exact match");

    /* 3. 1-ULP delta within tolerance -> within_tolerance PASS (not exact). */
    nat[2u * pitch + 5u * 4u + 1u] += 1u;
    CHECK(nvmtl_g1_shadow_diff_run_live(&lops, NVMTL_G1_DIFF_BACKEND_G2, &res, &skip) == 1 &&
              res.exact_match == 0 && res.within_tolerance == 1 && res.max_delta == 1u,
          "1-ULP delta passes within tolerance=1");
    CHECK(strstr(logc.last, "shadow-diff[g2]: status=within_tol") != NULL, "log line formatted for G2 within_tol");

    /* 4. Mismatched pixel at (3, 2) with delta=17 -> accurately reports delta, count, and (3, 2)
     *    while leaving authoritative RADV ref buffer completely untouched. */
    nat[2u * pitch + 3u * 4u + 2u] = (uint8_t)(ref[2u * pitch + 3u * 4u + 2u] - 17u);
    CHECK(nvmtl_g1_shadow_diff_run_live(&lops, NVMTL_G1_DIFF_BACKEND_G1, &res, &skip) == 1 &&
              res.within_tolerance == 0 && res.mismatched_pixels == 1ull && res.max_delta == 17u &&
              res.sample_count == 1u && res.samples[0].x == 3u && res.samples[0].y == 2u,
          "mismatch reports exact delta=17, count=1, coordinate (3,2)");
    CHECK(strstr(logc.last, "first=(3,2)") != NULL, "log line includes first mismatch coordinate");
    CHECK(memcmp(ref, ref_orig, bytes) == 0, "authoritative RADV reference buffer untouched");

    /* 5. Wait failure & readback failure record exact skip counters. */
    mctx.fail_wait = 1;
    CHECK(nvmtl_g1_shadow_diff_run_live(&lops, NVMTL_G1_DIFF_BACKEND_G1, &res, &skip) == -1 &&
              skip == NVMTL_G1_DIFF_SKIP_NATIVE_WAIT_FAIL,
          "wait failure records NATIVE_WAIT_FAIL skip");
    mctx.fail_wait = 0;
    mctx.fail_readback = 1;
    CHECK(nvmtl_g1_shadow_diff_run_live(&lops, NVMTL_G1_DIFF_BACKEND_G2, &res, &skip) == -1 &&
              skip == NVMTL_G1_DIFF_SKIP_REF_READBACK_FAIL,
          "readback failure records REF_READBACK_FAIL skip");

    nvmtl_g1_shadow_diff_stats st;
    nvmtl_g1_shadow_diff_stats_get(&st);
    CHECK(st.passes_compared == 3ull && st.passes_exact == 1ull && st.passes_within_tol == 2ull &&
              st.passes_mismatched == 1ull && st.passes_skipped == 2ull && st.worst_max_delta == 17u &&
              st.skip_reason_hist[NVMTL_G1_DIFF_SKIP_NATIVE_WAIT_FAIL] == 1ull &&
              st.skip_reason_hist[NVMTL_G1_DIFF_SKIP_REF_READBACK_FAIL] == 1ull,
          "shadow-diff telemetry tracks exact/tol/mismatch/skip histograms accurately");

    /* 6. Format mappers + G1/G2 shadow target VA override guards. */
    nvmtl_g1_shadow_diff_fmt df = NVMTL_G1_DIFF_FMT_RGBA8;
    CHECK(nvmtl_g1_shadow_diff_fmt_from_g1(NVMTL_G1_FMT_BGRA8_UNORM, &df) == 0 && df == NVMTL_G1_DIFF_FMT_BGRA8,
          "G1 BGRA8 mapped");
    CHECK(nvmtl_g1_shadow_diff_fmt_from_mtl(70u, &df) == 0 && df == NVMTL_G1_DIFF_FMT_RGBA8,
          "MTL RGBA8Unorm mapped");
    CHECK(nvmtl_g1_shadow_diff_fmt_from_mtl(115u, &df) != 0, "MTL RGBA16Float refused fail-closed");

    nvmtl_g1_runtime_capture *g1c = nvmtl_g1_runtime_capture_create();
    nvmtl_g1_runtime_capture_set_pass_info(g1c, 1u, 0, 0, 0, 64u, 64u, 1u, 0, 0);
    nvmtl_g1_color_attachment_desc ca0;
    memset(&ca0, 0, sizeof ca0);
    ca0.surface = make_linear_iosurf(0u, 0u, 0ull, 0ull);
    ca0.surface.is_iosurface = 0;
    ca0.surface.tiling = NVMTL_G1_TILING_LINEAR_BUFFER;
    ca0.surface.vmid_b_va = 0ull;
    nvmtl_g1_runtime_capture_set_color0(g1c, &ca0);
    CHECK(nvmtl_g1_runtime_capture_override_color0_va(g1c, 0x0000001020000000ull, 16384ull) != 0,
          "G1 shadow override refuses pass whose color0 had no valid VMID-B VA");
    ca0.surface.vmid_b_va = 0x0000001010000000ull;
    nvmtl_g1_runtime_capture_set_color0(g1c, &ca0);
    CHECK(nvmtl_g1_runtime_capture_override_color0_va(g1c, 0x0000001020000000ull, 16384ull) == 0,
          "G1 shadow override redirects valid color0 VA onto isolated shadow BO");
    nvmtl_g1_runtime_capture_destroy(g1c);

    nvmtl_g2_runtime_capture *g2c = nvmtl_g2_runtime_capture_create();
    nvmtl_g2_runtime_color_attachment g2ca;
    memset(&g2ca, 0, sizeof g2ca);
    g2ca.width = 64u; g2ca.height = 64u; g2ca.pitch_bytes = 256u; g2ca.format = 80u; g2ca.sample_count = 1u;
    g2ca.gpu_va = 0ull;
    nvmtl_g2_runtime_capture_set_color_attachment(g2c, 0u, &g2ca);
    CHECK(nvmtl_g2_runtime_capture_override_color0_va(g2c, 0x0000001030000000ull, 16384ull) != 0,
          "G2 shadow override refuses pass without valid VMID-B VA");
    g2ca.gpu_va = 0x0000001010000000ull;
    nvmtl_g2_runtime_capture_set_color_attachment(g2c, 0u, &g2ca);
    CHECK(nvmtl_g2_runtime_capture_override_color0_va(g2c, 0x0000001030000000ull, 16384ull) == 0,
          "G2 shadow override redirects valid color0 VA onto isolated shadow BO");
    nvmtl_g2_runtime_capture_destroy(g2c);

    nvmtl_g1_shadow_diff_set_log_sink(NULL, NULL);
    nvmtl_g1_shadow_diff_configure(NULL, NULL, 1);
    free(nat);
    free(ref);
    free(ref_orig);
}

static void test_shadow_diff_default_log_sink(void)
{
    /* The release syslog filter must keep structured shadow-diff pass/mismatch lines. */
    CHECK(nvmtl_log_failure("shadow-diff[g2]: status=exact roi=0,0+64x64 pixels=4096") == 1,
          "release log filter keeps shadow-diff[g2] exact summary");
    CHECK(nvmtl_log_failure("shadow-diff[g1]: status=mismatch mismatched=1 max_delta=17") == 1,
          "release log filter keeps shadow-diff[g1] mismatch summary");
    CHECK(nvmtl_log_failure("fps: 120.00 over 2.0 s (240 frames)") == 0,
          "release log filter still drops ordinary fps lines");

    const uint32_t w = 4u, h = 2u, pitch = 256u;
    const size_t bytes = (size_t)pitch * (size_t)h;
    uint8_t *buf = (uint8_t *)calloc(1u, bytes);
    if (!buf) { CHECK(0, "default-sink buffer alloc"); return; }

    mock_live_diff_ctx mctx = { buf, buf, w, h, pitch, bytes, NVMTL_G1_DIFF_FMT_RGBA8, 0, 0, 0 };
    nvmtl_g1_shadow_diff_live_ops lops = { mld_wait, mld_readback, mld_cleanup, &mctx };
    nvmtl_g1_shadow_diff_result res;
    nvmtl_g1_shadow_diff_skip_reason skip = NVMTL_G1_DIFF_SKIP_NONE;

    /* No sink registered: the coordinator must still emit the structured line (stderr default sink). */
    nvmtl_g1_shadow_diff_set_log_sink(NULL, NULL);
    nvmtl_g1_shadow_diff_set_max_logs(16u);
    nvmtl_g1_shadow_diff_configure("1", "1", 1);

    FILE *tmp = tmpfile();
    if (!tmp) {
        CHECK(0, "default-sink tmpfile");
        nvmtl_g1_shadow_diff_configure(NULL, NULL, 1);
        free(buf);
        return;
    }
    fflush(stderr);
    const int saved_fd = dup(fileno(stderr));
    if (saved_fd >= 0) (void)dup2(fileno(tmp), fileno(stderr));
    const int rc = nvmtl_g1_shadow_diff_run_live(&lops, NVMTL_G1_DIFF_BACKEND_G2, &res, &skip);
    fflush(stderr);
    if (saved_fd >= 0) {
        (void)dup2(saved_fd, fileno(stderr));
        close(saved_fd);
    }
    CHECK(rc == 1 && res.exact_match == 1 && skip == NVMTL_G1_DIFF_SKIP_NONE,
          "default sink path still compares exact");
    rewind(tmp);
    char line[512];
    const size_t got = fread(line, 1u, sizeof line - 1u, tmp);
    line[got] = '\0';
    fclose(tmp);
    CHECK(strstr(line, "shadow-diff[g2]: status=exact") != NULL,
          "no-sink coordinator emits structured shadow-diff[g2] line to stderr");
    CHECK(strstr(line, "exact=") != NULL && strstr(line, "mismatched=0") != NULL,
          "default sink line carries exact/mismatch summary");

    /* Canonical formatter used by probes/tests. */
    char canon[384];
    const size_t cn = nvmtl_g1_shadow_diff_format_live_line(NVMTL_G1_DIFF_BACKEND_G2, &res, canon, sizeof canon);
    CHECK(cn > 0u && strncmp(canon, "shadow-diff[g2]: status=exact", 29) == 0,
          "format_live_line emits canonical shadow-diff[g2] summary");
    char tiny[8];
    CHECK(nvmtl_g1_shadow_diff_format_live_line(NVMTL_G1_DIFF_BACKEND_G1, &res, tiny, sizeof tiny) == sizeof tiny - 1u &&
          tiny[sizeof tiny - 1u] == '\0',
          "format_live_line truncates cleanly into a tiny buffer");

    nvmtl_g1_shadow_diff_set_log_sink(NULL, NULL);
    nvmtl_g1_shadow_diff_configure(NULL, NULL, 1);
    free(buf);
}

int main(void)
{
    test_selector23_import_and_g1_capture();
    test_g2_iosurface_color_attachment_and_shadow_override();
    test_cache_eviction_and_fail_closed();
    test_multithread_contention();
    test_live_shadow_diff_coordinator();
    test_shadow_diff_default_log_sink();
    printf("test_native_iosurface_vmidb_shadowdiff: passed=%d failed=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
