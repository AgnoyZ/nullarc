/*
 * NullMoth NVIDIA driver for macOS — Offline WindowServer Hot-Path Test & Benchmark
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Strictly offline CPU-only verification suite (0 GPU/Metal/IOKit/WindowServer calls):
 *   1. Kill-switch (NVMTL_WS_HOTPATH_OPT) parsing & override tests
 *   2. Exact functional equivalence (OPT=0 vs OPT=1) across 10,000 randomized
 *      compositing operations, asserting bit-exact GPU draw state at every draw
 *   3. Strict 13-field IOSurface key validation & ID-reuse / epoch / ABA safety
 *   4. Bounded memory cap verification across 120,000+ unique IOSurfaces
 *   5. Sampler fast-key cache, inline scratch arena & encoder state pool tests
 *   6. Multi-threaded concurrency stress test (ASan + UBSan)
 *   7. Deterministic offline 120Hz WindowServer frame trace microbenchmark
 *      (500 frames x 40 quads) reporting OPT=0 vs OPT=1 ns/frame & % reduction
 */

#include "nvmtl_ws_hotpath.h"

#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));  \
            g_failures++;                                                      \
        }                                                                      \
    } while (0)

static uint64_t now_ns(void) {
#ifdef __APPLE__
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

/* Deterministic SplitMix64 PRNG */
static uint64_t rng_next(uint64_t *state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

static uint64_t mix_digest(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

/* ---- 1. Kill-Switch Tests ---- */

static void test_kill_switch(void) {
    CHECK(nvmtl_ws_hotpath_parse_env(NULL) == 1, "unset env defaults ON");
    CHECK(nvmtl_ws_hotpath_parse_env("") == 1, "empty env defaults ON");
    CHECK(nvmtl_ws_hotpath_parse_env("1") == 1, "1 enables");
    CHECK(nvmtl_ws_hotpath_parse_env("on") == 1, "on enables");
    CHECK(nvmtl_ws_hotpath_parse_env("true") == 1, "true enables");
    CHECK(nvmtl_ws_hotpath_parse_env("0") == 0, "0 disables");
    CHECK(nvmtl_ws_hotpath_parse_env("off") == 0, "off disables");
    CHECK(nvmtl_ws_hotpath_parse_env("OFF") == 0, "OFF disables");
    CHECK(nvmtl_ws_hotpath_parse_env("false") == 0, "false disables");
    CHECK(nvmtl_ws_hotpath_parse_env("FALSE") == 0, "FALSE disables");
    CHECK(nvmtl_ws_hotpath_parse_env("no") == 0, "no disables");
    CHECK(nvmtl_ws_hotpath_parse_env("NO") == 0, "NO disables");

    nvmtl_ws_hotpath_set_enabled_override(0);
    CHECK(nvmtl_ws_hotpath_enabled() == 0, "override 0 forces OFF");
    nvmtl_ws_hotpath_set_enabled_override(1);
    CHECK(nvmtl_ws_hotpath_enabled() == 1, "override 1 forces ON");
    nvmtl_ws_hotpath_set_enabled_override(-1);
}

/* ---- 2. IOSurface Cache Strict Key Validation, ID Reuse & Epoch Tests ---- */

static nvmtl_ws_surf_key make_base_surf_key(void) {
    nvmtl_ws_surf_key k;
    memset(&k, 0, sizeof k);
    k.surface_id = 4201u;
    k.plane = 0u;
    k.width = 1920u;
    k.height = 1080u;
    k.bytes_per_row = 7680u;
    k.surf_pixel_format = 0x42475241u; /* 'BGRA' */
    k.mtl_pixel_format = 80u;          /* MTLPixelFormatBGRA8Unorm */
    k.resource_options = 0x20u;
    k.usage_flags = 0x05u;
    k.fbo = 1u;
    k.surf_seed = 7u;
    k.alloc_size = 1920ull * 1080ull * 4ull;
    k.epoch = 3ull;
    return k;
}

static void test_surf_cache_strict_validation(void) {
    nvmtl_ws_hotpath_set_enabled_override(1);
    nvmtl_ws_hotpath_stats_reset();

    nvmtl_ws_surf_cache cache;
    nvmtl_ws_surf_cache_init(&cache);

    nvmtl_ws_surf_key base = make_base_surf_key();
    uint32_t slot = 0u, hit_slot = 0u;
    uint64_t gen = 0ull, hit_gen = 0ull, hit_tag = 0ull;

    CHECK(!nvmtl_ws_surf_cache_epoch_matches(&cache, 3ull), "epoch initially unsynced");
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &base, &hit_slot, &hit_gen, &hit_tag), "cold cache misses");

    int inserted = nvmtl_ws_surf_cache_insert(&cache, &base, 0xCAFEBABEull, &slot, &gen, NULL, NULL);
    CHECK(inserted == 1, "insert succeeds");
    CHECK(nvmtl_ws_surf_cache_epoch_matches(&cache, 3ull), "epoch synced after insert");
    CHECK(nvmtl_ws_surf_cache_count(&cache) == 1u, "count is 1");

    int hit = nvmtl_ws_surf_cache_lookup(&cache, &base, &hit_slot, &hit_gen, &hit_tag);
    CHECK(hit == 1 && hit_slot == slot && hit_gen == gen && hit_tag == 0xCAFEBABEull,
          "exact key hits with matching slot/gen/tag");

    /* Mutate EVERY single key field independently -> MUST MISS (zero stale hits!) */
    nvmtl_ws_surf_key m;
    m = base; m.surface_id++;
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &m, NULL, NULL, NULL), "surface_id mismatch misses");
    m = base; m.plane = 1u;
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &m, NULL, NULL, NULL), "plane mismatch misses");
    m = base; m.width = 1921u;
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &m, NULL, NULL, NULL), "width mismatch misses");
    m = base; m.height = 1081u;
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &m, NULL, NULL, NULL), "height mismatch misses");
    m = base; m.bytes_per_row = 7936u;
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &m, NULL, NULL, NULL), "bytes_per_row mismatch misses");
    m = base; m.surf_pixel_format = 0x52474241u;
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &m, NULL, NULL, NULL), "surf_pixel_format mismatch misses");
    m = base; m.mtl_pixel_format = 81u;
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &m, NULL, NULL, NULL), "mtl_pixel_format mismatch misses");
    m = base; m.resource_options = 0x00u;
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &m, NULL, NULL, NULL), "resource_options mismatch misses");
    m = base; m.usage_flags = 0x01u;
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &m, NULL, NULL, NULL), "usage_flags mismatch misses");
    m = base; m.fbo = 0u;
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &m, NULL, NULL, NULL), "fbo mismatch misses");
    m = base; m.surf_seed = 8u;
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &m, NULL, NULL, NULL), "surf_seed mismatch misses");
    m = base; m.alloc_size += 4096ull;
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &m, NULL, NULL, NULL), "alloc_size mismatch misses");
    m = base; m.epoch = 4ull;
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &m, NULL, NULL, NULL), "epoch mismatch misses");

    /* ABA generation check on slot invalidation */
    CHECK(nvmtl_ws_surf_cache_invalidate_slot(&cache, slot, gen + 99ull) == 0,
          "wrong generation must not invalidate slot");
    CHECK(nvmtl_ws_surf_cache_lookup(&cache, &base, NULL, NULL, NULL) == 1,
          "slot remains valid after rejected invalidation");
    CHECK(nvmtl_ws_surf_cache_invalidate_slot(&cache, slot, gen) == 1,
          "matching generation invalidates slot");
    CHECK(nvmtl_ws_surf_cache_count(&cache) == 0u, "count drops to 0");
    CHECK(!nvmtl_ws_surf_cache_lookup(&cache, &base, NULL, NULL, NULL), "invalidated slot misses");

    /* Surface-ID bulk invalidation across multiple planes */
    nvmtl_ws_surf_key p0 = base, p1 = base;
    p1.plane = 1u;
    CHECK(nvmtl_ws_surf_cache_insert(&cache, &p0, 1ull, NULL, NULL, NULL, NULL) == 1, "insert p0");
    CHECK(nvmtl_ws_surf_cache_insert(&cache, &p1, 2ull, NULL, NULL, NULL, NULL) == 1, "insert p1");
    CHECK(nvmtl_ws_surf_cache_invalidate_surface(&cache, base.surface_id) == 2u,
          "invalidate_surface clears both planes");
    CHECK(nvmtl_ws_surf_cache_count(&cache) == 0u, "count 0 after surface invalidate");

    /* Epoch retirement */
    CHECK(nvmtl_ws_surf_cache_insert(&cache, &p0, 10ull, NULL, NULL, NULL, NULL) == 1, "re-insert p0");
    CHECK(nvmtl_ws_surf_cache_invalidate_epoch(&cache, 4ull) == 1u, "epoch advance clears old entry");
    CHECK(nvmtl_ws_surf_cache_epoch_matches(&cache, 4ull), "new epoch matches");
    CHECK(!nvmtl_ws_surf_cache_epoch_matches(&cache, 3ull), "old epoch no longer matches");

    /* OPT=0 disables lookup and insert cleanly */
    nvmtl_ws_hotpath_set_enabled_override(0);
    CHECK(nvmtl_ws_surf_cache_insert(&cache, &p0, 10ull, NULL, NULL, NULL, NULL) == 0, "OPT=0 skips insert");
    CHECK(nvmtl_ws_surf_cache_lookup(&cache, &p0, NULL, NULL, NULL) == 0, "OPT=0 skips lookup");
    nvmtl_ws_hotpath_set_enabled_override(1);

    /* Identity alias eligibility policy */
    CHECK(nvmtl_ws_surf_alias_eligible(80u, 80u, 0, 1, 2u, 1u, 1u, 0) == 1, "exact 2D root eligible");
    CHECK(nvmtl_ws_surf_alias_eligible(80u, 81u, 0, 1, 2u, 1u, 1u, 0) == 0, "format mismatch ineligible");
    CHECK(nvmtl_ws_surf_alias_eligible(80u, 80u, 1, 1, 2u, 1u, 1u, 0) == 0, "parented view ineligible");
    CHECK(nvmtl_ws_surf_alias_eligible(80u, 80u, 0, 0, 2u, 1u, 1u, 0) == 0, "missing view ineligible");
    CHECK(nvmtl_ws_surf_alias_eligible(80u, 80u, 0, 1, 3u, 1u, 1u, 0) == 0, "non-2D ineligible");
    CHECK(nvmtl_ws_surf_alias_eligible(80u, 80u, 0, 1, 2u, 2u, 1u, 0) == 0, "multi-mip ineligible");
    CHECK(nvmtl_ws_surf_alias_eligible(80u, 80u, 0, 1, 2u, 1u, 2u, 0) == 0, "multi-layer ineligible");
    CHECK(nvmtl_ws_surf_alias_eligible(80u, 80u, 0, 1, 2u, 1u, 1u, 1) == 0, "vram backing ineligible");
    nvmtl_ws_hotpath_set_enabled_override(0);
    CHECK(nvmtl_ws_surf_alias_eligible(80u, 80u, 0, 1, 2u, 1u, 1u, 0) == 0, "OPT=0 disables identity alias");
    nvmtl_ws_hotpath_set_enabled_override(1);

    nvmtl_ws_surf_cache_destroy(&cache);
}

/* ---- 3. Bounded Memory Cap Test (120,000+ Unique Surfaces) ---- */

static void test_bounded_memory_caps(void) {
    nvmtl_ws_hotpath_set_enabled_override(1);

    nvmtl_ws_surf_cache sc;
    nvmtl_ws_surf_cache_init(&sc);
    nvmtl_ws_surf_key k = make_base_surf_key();
    uint32_t max_seen = 0u;
    uint64_t evictions_seen = 0ull;

    for (uint32_t i = 0u; i < 120000u; i++) {
        k.surface_id = 10000u + i;
        k.width = 64u + (i & 1023u);
        k.height = 64u + ((i >> 3) & 511u);
        int evicted = 0;
        uint32_t slot = 0u;
        int ok = nvmtl_ws_surf_cache_insert(&sc, &k, (uint64_t)i, &slot, NULL, &evicted, NULL);
        CHECK(ok == 1 && slot < NVMTL_WS_SURF_CACHE_CAP, "bounded surface insert stays in range");
        if (evicted) evictions_seen++;
        if ((i & 4095u) == 0u) {
            uint32_t cnt = nvmtl_ws_surf_cache_count(&sc);
            if (cnt > max_seen) max_seen = cnt;
            CHECK(cnt <= NVMTL_WS_SURF_CACHE_CAP, "surface cache never exceeds cap");
        }
    }
    CHECK(nvmtl_ws_surf_cache_count(&sc) <= NVMTL_WS_SURF_CACHE_CAP, "final surface cache count <= cap");
    CHECK(evictions_seen > 119000ull, "evictions occurred under 120k unique surfaces");
    nvmtl_ws_surf_cache_destroy(&sc);

    /* Sampler cache cap across 10,000 unique samplers */
    nvmtl_ws_sampler_cache smc;
    nvmtl_ws_sampler_cache_init(&smc);
    for (uint32_t i = 0u; i < 10000u; i++) {
        nvmtl_ws_sampler_key sk;
        memset(&sk, 0, sizeof sk);
        sk.min_filter = i & 1u;
        sk.mag_filter = (i >> 1) & 1u;
        sk.mip_filter = i % 3u;
        sk.address_s = i % 6u;
        sk.address_t = (i / 6u) % 6u;
        sk.lod_min_bits = nvmtl_ws_float_bits((float)(i % 100u) * 0.125f);
        sk.lod_max_bits = nvmtl_ws_float_bits((float)(100u + i));
        sk.flags = 1u;
        uint32_t slot = 0u;
        CHECK(nvmtl_ws_sampler_cache_insert(&smc, &sk, &slot, NULL, NULL) == 1 &&
              slot < NVMTL_WS_SAMPLER_CACHE_CAP, "sampler insert within cap");
    }
    CHECK(nvmtl_ws_sampler_cache_count(&smc) <= NVMTL_WS_SAMPLER_CACHE_CAP, "sampler cache count <= 64");
    nvmtl_ws_sampler_cache_destroy(&smc);

    /* Encoder state pool cap across 256 concurrent states */
    nvmtl_ws_enc_pool pool;
    nvmtl_ws_enc_pool_init(&pool);
    nvmtl_ws_enc_state *states[256];
    for (int i = 0; i < 256; i++) {
        states[i] = nvmtl_ws_enc_pool_acquire(&pool);
        CHECK(states[i] != NULL, "pool acquire returns state");
        states[i]->pipe_obj = (const void *)(uintptr_t)(0x1000u + (unsigned)i);
        states[i]->pipe_valid = 1u;
    }
    for (int i = 0; i < 256; i++) {
        nvmtl_ws_enc_pool_release(&pool, states[i]);
    }
    CHECK(nvmtl_ws_enc_pool_count(&pool) == NVMTL_WS_ENC_POOL_CAP,
          "encoder state pool strictly bounded at 64");
    /* Verify re-acquired item was scrubbed clean */
    nvmtl_ws_enc_state *reused = nvmtl_ws_enc_pool_acquire(&pool);
    CHECK(reused != NULL && reused->pipe_valid == 0u && reused->pipe_obj == NULL,
          "re-acquired encoder state is cleanly scrubbed");
    nvmtl_ws_enc_pool_release(&pool, reused);
    nvmtl_ws_enc_pool_destroy(&pool);
}

/* ---- 4. Scratch Inline Arena & Heap Fallback Tests ---- */

static void test_scratch_arena(void) {
    nvmtl_ws_hotpath_set_enabled_override(1);
    nvmtl_ws_hotpath_stats_reset();

    nvmtl_ws_scratch sc;
    nvmtl_ws_scratch_init(&sc);

    /* Small aligned allocations stay inline */
    void *p1 = nvmtl_ws_scratch_alloc(&sc, 17u, 16u);
    void *p2 = nvmtl_ws_scratch_alloc(&sc, 64u, 16u);
    void *p3 = nvmtl_ws_scratch_alloc(&sc, 128u, 8u);
    CHECK(p1 != NULL && p2 != NULL && p3 != NULL, "inline allocs succeed");
    CHECK(((uintptr_t)p1 & 15u) == 0u && ((uintptr_t)p2 & 15u) == 0u && ((uintptr_t)p3 & 7u) == 0u,
          "inline allocs honor alignment");
    CHECK(sc.overflow_count == 0u, "small allocs stay inline (0 heap)");
    memset(p1, 0xAA, 17u);
    memset(p2, 0x55, 64u);
    memset(p3, 0x33, 128u);

    /* Large allocation (>4 KiB) spills cleanly to heap overflow */
    void *big = nvmtl_ws_scratch_alloc(&sc, 8192u, 64u);
    CHECK(big != NULL && ((uintptr_t)big & 63u) == 0u, "large alloc aligned 64B");
    CHECK(sc.overflow_count == 1u, "large alloc recorded in overflow list");
    memset(big, 0x77, 8192u);

    /* Overflow-size guard */
    CHECK(nvmtl_ws_scratch_alloc(&sc, SIZE_MAX - 8u, 16u) == NULL, "huge overflow size rejected");

    nvmtl_ws_scratch_reset(&sc);
    CHECK(sc.inline_used == 0u && sc.overflow_count == 0u && sc.overflow_head == NULL,
          "reset frees overflow and rewinds inline cursor");

    /* OPT=0 forces heap allocation for all sizes */
    nvmtl_ws_hotpath_set_enabled_override(0);
    void *h1 = nvmtl_ws_scratch_alloc(&sc, 32u, 16u);
    CHECK(h1 != NULL && sc.overflow_count == 1u, "OPT=0 uses heap fallback");
    memset(h1, 0x11, 32u);
    nvmtl_ws_scratch_destroy(&sc);

    nvmtl_ws_hotpath_set_enabled_override(1);
}

/* ---- 5. Functional Equivalence Test (OPT=0 vs OPT=1 over 10,000 Randomized Ops) ---- */

typedef struct mock_gpu_state {
    const void *pipe_obj;
    const void *vk_pipe;
    uint32_t vp_bits[6];
    uint32_t sc[4];
    int cull;
    uint32_t topo;
    const void *tex_sv[2][16];
    const void *tex_stv[2][16];
    const void *samp_vk[2][16];
    uint32_t samp_lo[2][16];
    uint32_t samp_hi[2][16];
    const void *buf_vk[2][32];
    uint64_t buf_off[2][32];
    uint64_t buf_size[2][32];
    uint64_t emitted_cmds;
    uint64_t draw_count;
    uint64_t draw_digest;
} mock_gpu_state;

static void mock_gpu_record_draw(mock_gpu_state *g) {
    uint64_t d = g->draw_digest;
    d = mix_digest(d, (uintptr_t)g->pipe_obj);
    d = mix_digest(d, (uintptr_t)g->vk_pipe);
    for (int i = 0; i < 6; i++) d = mix_digest(d, g->vp_bits[i]);
    for (int i = 0; i < 4; i++) d = mix_digest(d, g->sc[i]);
    d = mix_digest(d, (uint64_t)(uint32_t)g->cull);
    d = mix_digest(d, g->topo);
    for (int st = 0; st < 2; st++) {
        for (int i = 0; i < 16; i++) {
            d = mix_digest(d, (uintptr_t)g->tex_sv[st][i]);
            d = mix_digest(d, (uintptr_t)g->tex_stv[st][i]);
            d = mix_digest(d, (uintptr_t)g->samp_vk[st][i]);
            d = mix_digest(d, ((uint64_t)g->samp_lo[st][i] << 32) | g->samp_hi[st][i]);
        }
        for (int i = 0; i < 32; i++) {
            d = mix_digest(d, (uintptr_t)g->buf_vk[st][i]);
            d = mix_digest(d, g->buf_off[st][i]);
            d = mix_digest(d, g->buf_size[st][i]);
        }
    }
    g->draw_digest = d;
    g->draw_count++;
}

static void run_randomized_trace(int opt_on, uint64_t seed, mock_gpu_state *out_gpu) {
    nvmtl_ws_hotpath_set_enabled_override(opt_on);
    memset(out_gpu, 0, sizeof *out_gpu);

    nvmtl_ws_enc_pool pool;
    nvmtl_ws_enc_pool_init(&pool);
    nvmtl_ws_enc_state *enc = nvmtl_ws_enc_pool_acquire(&pool);
    uint64_t rng = seed;

    /* Synthetic pools of pipelines, textures, samplers, buffers */
    const void *pipes[6] = {
        (void *)0x10010, (void *)0x10020, (void *)0x10030,
        (void *)0x10040, (void *)0x10050, (void *)0x10060
    };
    const int pipe_tess[6] = { 0, 0, 0, 0, 1, 0 };
    uint64_t tex_igen[12];
    uint32_t tex_seed[12];
    for (int i = 0; i < 12; i++) { tex_igen[i] = 1ull; tex_seed[i] = 1u; }

    for (uint32_t step = 0u; step < 10000u; step++) {
        uint64_t r = rng_next(&rng);
        uint32_t op = (uint32_t)(r % 16u);

        switch (op) {
        case 0: /* setRenderPipelineState (heavy repeat bias) */ {
            uint32_t pid = (r & 0x300u) ? 0u : (uint32_t)((r >> 12) % 6u);
            if (nvmtl_ws_enc_set_pipeline(enc, pipes[pid], pipes[pid], pipe_tess[pid])) {
                out_gpu->pipe_obj = pipes[pid];
                out_gpu->vk_pipe = pipes[pid];
                if (pipe_tess[pid]) out_gpu->topo = 3u;
                out_gpu->emitted_cmds++;
            }
            break;
        }
        case 1: /* setViewport (include -0.0f vs +0.0f) */ {
            uint32_t vid = (uint32_t)((r >> 8) % 4u);
            float ox = (vid == 3u) ? -0.0f : 0.0f;
            float w = (vid == 2u) ? 1280.0f : 2560.0f;
            float h = (vid == 2u) ? 720.0f : 1440.0f;
            if (nvmtl_ws_enc_set_viewport(enc, ox, 0.0f, w, h, 0.0f, 1.0f)) {
                out_gpu->vp_bits[0] = nvmtl_ws_float_bits(ox);
                out_gpu->vp_bits[1] = nvmtl_ws_float_bits(0.0f);
                out_gpu->vp_bits[2] = nvmtl_ws_float_bits(w);
                out_gpu->vp_bits[3] = nvmtl_ws_float_bits(h);
                out_gpu->vp_bits[4] = nvmtl_ws_float_bits(0.0f);
                out_gpu->vp_bits[5] = nvmtl_ws_float_bits(1.0f);
                out_gpu->emitted_cmds++;
            }
            break;
        }
        case 2: /* setScissorRect */ {
            uint32_t sid = (uint32_t)((r >> 8) % 4u);
            uint32_t sx = sid * 16u, sy = sid * 8u, sw = 2560u - sx, sh = 1440u - sy;
            if (nvmtl_ws_enc_set_scissor(enc, sx, sy, sw, sh)) {
                out_gpu->sc[0] = sx; out_gpu->sc[1] = sy; out_gpu->sc[2] = sw; out_gpu->sc[3] = sh;
                out_gpu->emitted_cmds++;
            }
            break;
        }
        case 3: /* setCullMode / winding */ {
            int cull = (int)((r >> 8) & 7u);
            if (nvmtl_ws_enc_set_cull(enc, cull)) {
                out_gpu->cull = cull;
                out_gpu->emitted_cmds++;
            }
            break;
        }
        case 4:
        case 5: /* setFragmentTexture / setVertexTexture */ {
            uint32_t stage = (op == 4u) ? NVMTL_WS_STAGE_FRAGMENT : NVMTL_WS_STAGE_VERTEX;
            uint32_t slot = (uint32_t)((r >> 8) % 4u);
            uint32_t tid = (uint32_t)((r >> 12) % 12u);
            const void *tptr = (const void *)(uintptr_t)(0x20000u + tid * 64u);
            const void *sv = (const void *)(uintptr_t)(0x30000u + tid * 64u + tex_igen[tid]);
            const void *stv = (tid & 1u) ? (const void *)(uintptr_t)(0x40000u + tid * 64u) : NULL;
            if (nvmtl_ws_enc_set_texture(enc, stage, slot, tptr, sv, stv, tex_igen[tid], tex_seed[tid])) {
                out_gpu->tex_sv[stage][slot] = sv;
                out_gpu->tex_stv[stage][slot] = stv;
                out_gpu->emitted_cmds++;
            }
            break;
        }
        case 6: /* bump texture _iGen or seed (simulates in-place epoch upgrade) */ {
            uint32_t tid = (uint32_t)((r >> 8) % 12u);
            if ((r >> 16) & 1u) tex_igen[tid]++; else tex_seed[tid]++;
            break;
        }
        case 7:
        case 8: /* setFragmentSamplerState / setVertexSamplerState (with LOD clamps) */ {
            uint32_t stage = (op == 7u) ? NVMTL_WS_STAGE_FRAGMENT : NVMTL_WS_STAGE_VERTEX;
            uint32_t slot = (uint32_t)((r >> 8) % 3u);
            uint32_t smid = (uint32_t)((r >> 12) % 4u);
            const void *sptr = (smid == 3u) ? NULL : (const void *)(uintptr_t)(0x50000u + smid * 32u);
            const void *vks = sptr;
            float lo = ((r >> 16) & 3u) == 0u ? 1.0f : 0.0f;
            float hi = ((r >> 18) & 3u) == 0u ? 8.0f : 1000.0f;
            if (nvmtl_ws_enc_set_sampler(enc, stage, slot, sptr, vks, lo, hi)) {
                out_gpu->samp_vk[stage][slot] = vks;
                out_gpu->samp_lo[stage][slot] = nvmtl_ws_float_bits(lo);
                out_gpu->samp_hi[stage][slot] = nvmtl_ws_float_bits(hi);
                out_gpu->emitted_cmds++;
            }
            break;
        }
        case 9:
        case 10: /* setVertexBuffer / setFragmentBuffer */ {
            uint32_t stage = (op == 9u) ? NVMTL_WS_STAGE_VERTEX : NVMTL_WS_STAGE_FRAGMENT;
            uint32_t slot = (uint32_t)((r >> 8) % 6u);
            uint32_t bid = (uint32_t)((r >> 12) % 6u);
            const void *bptr = (const void *)(uintptr_t)(0x60000u + bid * 64u);
            uint64_t bsize = 65536ull;
            uint64_t boff = ((r >> 16) % 4u) * 256ull;
            if (nvmtl_ws_enc_set_buffer(enc, stage, slot, bptr, bptr, boff, bsize)) {
                out_gpu->buf_vk[stage][slot] = bptr;
                out_gpu->buf_off[stage][slot] = boff;
                out_gpu->buf_size[stage][slot] = bsize;
                out_gpu->emitted_cmds++;
            }
            break;
        }
        case 11: /* setVertexBufferOffset / setFragmentBufferOffset */ {
            uint32_t stage = (uint32_t)((r >> 8) & 1u);
            uint32_t slot = (uint32_t)((r >> 9) % 6u);
            uint64_t boff = ((r >> 16) % 4u) * 256ull;
            if (out_gpu->buf_vk[stage][slot] != NULL) {
                if (nvmtl_ws_enc_set_buffer_offset(enc, stage, slot, boff)) {
                    out_gpu->buf_off[stage][slot] = boff;
                    out_gpu->emitted_cmds++;
                }
            }
            break;
        }
        case 12: /* setVertexBytes / setFragmentBytes (invalidates buffer slot) */ {
            uint32_t stage = (uint32_t)((r >> 8) & 1u);
            uint32_t slot = (uint32_t)((r >> 9) % 6u);
            const void *ring = (const void *)(uintptr_t)0x90000u;
            uint64_t roff = (step & 127u) * 256ull;
            nvmtl_ws_enc_invalidate_buffer(enc, stage, slot);
            out_gpu->buf_vk[stage][slot] = ring;
            out_gpu->buf_off[stage][slot] = roff;
            out_gpu->buf_size[stage][slot] = 65536ull;
            out_gpu->emitted_cmds++;
            break;
        }
        case 13: /* embedded argument-buffer bind (invalidates stage tex+samp) */ {
            uint32_t stage = (uint32_t)((r >> 8) & 1u);
            nvmtl_ws_enc_invalidate_stage_tex_samp(enc, stage);
            out_gpu->tex_sv[stage][0] = (const void *)(uintptr_t)0xA0000u;
            out_gpu->samp_vk[stage][0] = (const void *)(uintptr_t)0xB0000u;
            out_gpu->emitted_cmds++;
            break;
        }
        case 14: /* new encoder (endEncoding + acquire new encoder) */ {
            nvmtl_ws_enc_pool_release(&pool, enc);
            enc = nvmtl_ws_enc_pool_acquire(&pool);
            memset(out_gpu->tex_sv, 0, sizeof out_gpu->tex_sv);
            memset(out_gpu->tex_stv, 0, sizeof out_gpu->tex_stv);
            memset(out_gpu->samp_vk, 0, sizeof out_gpu->samp_vk);
            memset(out_gpu->samp_lo, 0, sizeof out_gpu->samp_lo);
            memset(out_gpu->samp_hi, 0, sizeof out_gpu->samp_hi);
            memset(out_gpu->buf_vk, 0, sizeof out_gpu->buf_vk);
            memset(out_gpu->buf_off, 0, sizeof out_gpu->buf_off);
            memset(out_gpu->buf_size, 0, sizeof out_gpu->buf_size);
            out_gpu->pipe_obj = NULL;
            out_gpu->vk_pipe = NULL;
            out_gpu->topo = 0u;
            break;
        }
        case 15: /* draw call (sets topology + captures GPU state digest) */ {
            uint32_t topo = ((r >> 8) % 5u == 0u) ? 4u : 3u; /* Triangle vs TriangleStrip */
            if (nvmtl_ws_enc_set_topology(enc, topo)) {
                out_gpu->topo = topo;
                out_gpu->emitted_cmds++;
            }
            mock_gpu_record_draw(out_gpu);
            break;
        }
        default:
            break;
        }
    }

    nvmtl_ws_enc_pool_release(&pool, enc);
    nvmtl_ws_enc_pool_destroy(&pool);
}

static void test_functional_equivalence(void) {
    mock_gpu_state baseline, optimized;
    nvmtl_ws_hotpath_stats_reset();

    run_randomized_trace(0, 0xDEADBEEF12345678ull, &baseline);
    run_randomized_trace(1, 0xDEADBEEF12345678ull, &optimized);

    CHECK(baseline.draw_count == optimized.draw_count && baseline.draw_count > 500u,
          "same draw count between OPT=0 and OPT=1");
    CHECK(baseline.draw_digest == optimized.draw_digest,
          "BIT-EXACT GPU state equivalence across all draws (OPT=0 == OPT=1)");
    CHECK(optimized.emitted_cmds < baseline.emitted_cmds,
          "OPT=1 elides redundant state commands compared to OPT=0");
}

/* ---- 6. Multi-Threaded Concurrency Stress Test (ASan + UBSan) ---- */

typedef struct stress_ctx {
    nvmtl_ws_surf_cache *surf_cache;
    nvmtl_ws_sampler_cache *samp_cache;
    nvmtl_ws_enc_pool *enc_pool;
    uint32_t tid;
    uint32_t iters;
    int errors;
} stress_ctx;

static void *stress_worker(void *arg) {
    stress_ctx *ctx = (stress_ctx *)arg;
    uint64_t rng = 0x100000001ull * (uint64_t)(ctx->tid + 1u);
    nvmtl_ws_scratch sc;
    nvmtl_ws_scratch_init(&sc);

    for (uint32_t i = 0u; i < ctx->iters; i++) {
        uint64_t r = rng_next(&rng);
        nvmtl_ws_surf_key k = make_base_surf_key();
        k.surface_id = 100u + (uint32_t)(r % 96u);
        k.plane = (uint32_t)((r >> 8) & 1u);
        k.width = 256u + (uint32_t)((r >> 10) & 3u) * 256u;
        k.epoch = 1ull + ((i >> 11) & 3u);

        uint32_t slot = 0u;
        uint64_t gen = 0ull, tag = 0ull;
        if (!nvmtl_ws_surf_cache_lookup(ctx->surf_cache, &k, &slot, &gen, &tag)) {
            uint64_t ins_tag = ((uint64_t)k.surface_id << 32) | k.width;
            (void)nvmtl_ws_surf_cache_insert(ctx->surf_cache, &k, ins_tag, &slot, &gen, NULL, NULL);
        } else {
            uint64_t expect = ((uint64_t)k.surface_id << 32) | k.width;
            if (tag != expect) ctx->errors++;
            if ((r & 31u) == 0u) {
                (void)nvmtl_ws_surf_cache_invalidate_slot(ctx->surf_cache, slot, gen);
            }
        }
        if ((r & 511u) == 0u) {
            (void)nvmtl_ws_surf_cache_invalidate_surface(ctx->surf_cache, k.surface_id);
        }
        if ((r & 2047u) == 0u) {
            (void)nvmtl_ws_surf_cache_invalidate_epoch(ctx->surf_cache, k.epoch);
        }

        /* Concurrent sampler cache */
        nvmtl_ws_sampler_key sk;
        memset(&sk, 0, sizeof sk);
        sk.min_filter = (uint32_t)(r & 1u);
        sk.mag_filter = (uint32_t)((r >> 1) & 1u);
        sk.address_s = (uint32_t)((r >> 2) % 6u);
        sk.lod_max_bits = nvmtl_ws_float_bits((float)(1u + ((r >> 6) & 7u)));
        sk.flags = 1u;
        if (!nvmtl_ws_sampler_cache_lookup(ctx->samp_cache, &sk, &slot, &gen)) {
            (void)nvmtl_ws_sampler_cache_insert(ctx->samp_cache, &sk, &slot, &gen, NULL);
        }

        /* Concurrent encoder state pool + scratch */
        nvmtl_ws_enc_state *enc = nvmtl_ws_enc_pool_acquire(ctx->enc_pool);
        if (!enc) {
            ctx->errors++;
        } else {
            (void)nvmtl_ws_enc_set_viewport(enc, 0.f, 0.f, 1920.f, 1080.f, 0.f, 1.f);
            (void)nvmtl_ws_enc_set_viewport(enc, 0.f, 0.f, 1920.f, 1080.f, 0.f, 1.f);
            nvmtl_ws_enc_pool_release(ctx->enc_pool, enc);
        }

        void *mem = nvmtl_ws_scratch_alloc(&sc, 64u + (size_t)(r & 255u), 16u);
        if (!mem) ctx->errors++;
        else ((uint8_t *)mem)[0] = (uint8_t)ctx->tid;
        if ((i & 15u) == 15u) nvmtl_ws_scratch_reset(&sc);
    }

    nvmtl_ws_scratch_destroy(&sc);
    return NULL;
}

static void test_multithreaded_stress(void) {
    nvmtl_ws_hotpath_set_enabled_override(1);
    nvmtl_ws_surf_cache surf_cache;
    nvmtl_ws_sampler_cache samp_cache;
    nvmtl_ws_enc_pool enc_pool;
    nvmtl_ws_surf_cache_init(&surf_cache);
    nvmtl_ws_sampler_cache_init(&samp_cache);
    nvmtl_ws_enc_pool_init(&enc_pool);

    enum { NTHREADS = 6, ITERS = 12000 };
    pthread_t threads[NTHREADS];
    stress_ctx ctx[NTHREADS];

    for (int t = 0; t < NTHREADS; t++) {
        ctx[t].surf_cache = &surf_cache;
        ctx[t].samp_cache = &samp_cache;
        ctx[t].enc_pool = &enc_pool;
        ctx[t].tid = (uint32_t)t;
        ctx[t].iters = ITERS;
        ctx[t].errors = 0;
        CHECK(pthread_create(&threads[t], NULL, stress_worker, &ctx[t]) == 0,
              "pthread_create succeeds");
    }
    int total_errors = 0;
    for (int t = 0; t < NTHREADS; t++) {
        pthread_join(threads[t], NULL);
        total_errors += ctx[t].errors;
    }
    CHECK(total_errors == 0, "multi-threaded stress produced 0 errors/tag mismatches");
    CHECK(nvmtl_ws_surf_cache_count(&surf_cache) <= NVMTL_WS_SURF_CACHE_CAP,
          "surf_cache stayed bounded under concurrency");
    CHECK(nvmtl_ws_sampler_cache_count(&samp_cache) <= NVMTL_WS_SAMPLER_CACHE_CAP,
          "samp_cache stayed bounded under concurrency");
    CHECK(nvmtl_ws_enc_pool_count(&enc_pool) <= NVMTL_WS_ENC_POOL_CAP,
          "enc_pool stayed bounded under concurrency");

    nvmtl_ws_enc_pool_destroy(&enc_pool);
    nvmtl_ws_sampler_cache_destroy(&samp_cache);
    nvmtl_ws_surf_cache_destroy(&surf_cache);
}

/* ---- 7. Deterministic Offline WindowServer 120Hz Compositing Microbenchmark ---- */

typedef struct bench_backing {
    uint32_t id;
    uint32_t w, h, bpr, fmt;
    uint64_t view_handle;
    char key_str[96];
} bench_backing;

/* Simulated baseline string-key table (models NSString stringWithFormat + NSMapTable lookup) */
typedef struct bench_baseline_table {
    bench_backing items[64];
    uint32_t count;
} bench_baseline_table;

static bench_backing *baseline_table_lookup_or_insert(bench_baseline_table *t,
                                                      const nvmtl_ws_surf_key *k,
                                                      uint64_t *view_creates) {
    char keybuf[96];
    int n = snprintf(keybuf, sizeof keybuf, "%u/%u/%ux%u/%u/%u/%u",
                     k->surface_id, k->plane, k->width, k->height,
                     k->mtl_pixel_format, k->resource_options, k->fbo);
    (void)n;
    for (uint32_t i = 0u; i < t->count; i++) {
        if (strcmp(t->items[i].key_str, keybuf) == 0) {
            /* Baseline path creates a new alias VkImageView + allocates/frees wrapper per wrap */
            void *tmp_view = malloc(64u);
            if (tmp_view) {
                memset(tmp_view, 0, 64u);
                ((uint64_t *)tmp_view)[0] = t->items[i].view_handle;
                (*view_creates)++;
                free(tmp_view);
            }
            return &t->items[i];
        }
    }
    uint32_t idx = t->count < 64u ? t->count++ : (k->surface_id & 63u);
    bench_backing *b = &t->items[idx];
    b->id = k->surface_id;
    b->w = k->width;
    b->h = k->height;
    b->bpr = k->bytes_per_row;
    b->fmt = k->mtl_pixel_format;
    b->view_handle = 0x700000ull + (uint64_t)k->surface_id;
    memcpy(b->key_str, keybuf, sizeof b->key_str);
    (*view_creates)++;
    return b;
}

typedef struct bench_result {
    double ns_per_frame;
    double total_ms;
    uint64_t draw_digest;
    uint64_t emitted_cmds;
    uint64_t view_creates;
    nvmtl_ws_hotpath_stats stats;
} bench_result;

static bench_result run_ws_120hz_bench(int opt_on, uint32_t frames, uint32_t quads_per_frame) {
    nvmtl_ws_hotpath_set_enabled_override(opt_on);
    nvmtl_ws_hotpath_stats_reset();

    nvmtl_ws_surf_cache surf_cache;
    nvmtl_ws_sampler_cache samp_cache;
    nvmtl_ws_enc_pool enc_pool;
    nvmtl_ws_scratch scratch;
    nvmtl_ws_surf_cache_init(&surf_cache);
    nvmtl_ws_sampler_cache_init(&samp_cache);
    nvmtl_ws_enc_pool_init(&enc_pool);
    nvmtl_ws_scratch_init(&scratch);

    bench_baseline_table base_tbl;
    memset(&base_tbl, 0, sizeof base_tbl);
    bench_backing *fast_slots[NVMTL_WS_SURF_CACHE_CAP];
    memset(fast_slots, 0, sizeof fast_slots);

    /* 28 active desktop window/layer IOSurfaces (typical macOS desktop + menu bar + Dock + overlays) */
    enum { NUM_SURFACES = 28, NUM_PIPELINES = 3, NUM_SAMPLERS = 2 };
    nvmtl_ws_surf_key surf_keys[NUM_SURFACES];
    for (uint32_t i = 0u; i < NUM_SURFACES; i++) {
        memset(&surf_keys[i], 0, sizeof surf_keys[i]);
        surf_keys[i].surface_id = 5000u + i;
        surf_keys[i].plane = 0u;
        surf_keys[i].width = (i < 4u) ? 2560u : (512u + (i * 64u));
        surf_keys[i].height = (i < 4u) ? 1440u : (384u + (i * 32u));
        surf_keys[i].bytes_per_row = surf_keys[i].width * 4u;
        surf_keys[i].surf_pixel_format = 0x42475241u;
        surf_keys[i].mtl_pixel_format = 80u;
        surf_keys[i].resource_options = 0x20u;
        surf_keys[i].fbo = 0u;
        surf_keys[i].alloc_size = (uint64_t)surf_keys[i].bytes_per_row * surf_keys[i].height;
        surf_keys[i].epoch = 1ull;
    }

    const void *pipes[NUM_PIPELINES] = { (void *)0x11000, (void *)0x12000, (void *)0x13000 };
    const void *samplers[NUM_SAMPLERS] = { (void *)0x21000, (void *)0x22000 };
    const void *vbuf = (void *)0x31000;
    const void *fbuf = (void *)0x32000;

    nvmtl_ws_sampler_key sm_keys[NUM_SAMPLERS];
    for (uint32_t i = 0u; i < NUM_SAMPLERS; i++) {
        memset(&sm_keys[i], 0, sizeof sm_keys[i]);
        sm_keys[i].min_filter = 1u;
        sm_keys[i].mag_filter = 1u;
        sm_keys[i].mip_filter = i;
        sm_keys[i].address_s = 0u;
        sm_keys[i].address_t = 0u;
        sm_keys[i].max_anisotropy = 1u;
        sm_keys[i].lod_max_bits = nvmtl_ws_float_bits(1000.0f);
        sm_keys[i].flags = 1u;
    }

    mock_gpu_state gpu;
    memset(&gpu, 0, sizeof gpu);
    uint64_t view_creates = 0ull;

    const uint64_t t0 = now_ns();
    for (uint32_t f = 0u; f < frames; f++) {
        nvmtl_ws_enc_state *enc = nvmtl_ws_enc_pool_acquire(&enc_pool);
        nvmtl_ws_scratch_reset(&scratch);

        /* Reset per-pass mock GPU bindings */
        gpu.pipe_obj = NULL;
        gpu.vk_pipe = NULL;
        gpu.topo = 0u;

        for (uint32_t q = 0u; q < quads_per_frame; q++) {
            /* WindowServer clusters quads by pipeline/sampler/viewport and re-wraps visible surfaces */
            const uint32_t pid = (q < 26u) ? 0u : ((q < 36u) ? 1u : 2u);
            const uint32_t sid = (q < 32u) ? 0u : 1u;
            const uint32_t surf_idx = (q < NUM_SURFACES) ? q : (q % 8u); /* repeated tiles/glyph atlases */

            /* 1. Surface texture wrap (31.3% audit hotspot) */
            bench_backing *bk = NULL;
            if (opt_on) {
                uint32_t slot = 0u;
                if (nvmtl_ws_surf_cache_lookup(&surf_cache, &surf_keys[surf_idx], &slot, NULL, NULL) &&
                    fast_slots[slot]) {
                    bk = fast_slots[slot];
                    nvmtl_ws_hotpath_note_identity_alias();
                } else {
                    bk = baseline_table_lookup_or_insert(&base_tbl, &surf_keys[surf_idx], &view_creates);
                    if (nvmtl_ws_surf_cache_insert(&surf_cache, &surf_keys[surf_idx], bk->view_handle,
                                                   &slot, NULL, NULL, NULL)) {
                        fast_slots[slot] = bk;
                    }
                }
            } else {
                bk = baseline_table_lookup_or_insert(&base_tbl, &surf_keys[surf_idx], &view_creates);
            }

            /* 2. Sampler descriptor lookup (3.2% audit hotspot) */
            if (opt_on) {
                uint32_t sslot = 0u;
                if (!nvmtl_ws_sampler_cache_lookup(&samp_cache, &sm_keys[sid], &sslot, NULL)) {
                    (void)nvmtl_ws_sampler_cache_insert(&samp_cache, &sm_keys[sid], &sslot, NULL, NULL);
                }
            } else {
                void *tmp_sm = malloc(48u);
                if (tmp_sm) {
                    memset(tmp_sm, 0, 48u);
                    free(tmp_sm);
                }
            }

            /* 3. Render state/pipeline/bind loop (29.5% audit hotspot) */
            if (nvmtl_ws_enc_set_pipeline(enc, pipes[pid], pipes[pid], 0)) {
                gpu.pipe_obj = pipes[pid];
                gpu.vk_pipe = pipes[pid];
                gpu.emitted_cmds += 5u; /* bind pipeline + cull + vp + sc + depth/stencil */
            }
            if (nvmtl_ws_enc_set_viewport(enc, 0.f, 0.f, 2560.f, 1440.f, 0.f, 1.f)) {
                gpu.vp_bits[0] = nvmtl_ws_float_bits(0.f);
                gpu.vp_bits[1] = nvmtl_ws_float_bits(0.f);
                gpu.vp_bits[2] = nvmtl_ws_float_bits(2560.f);
                gpu.vp_bits[3] = nvmtl_ws_float_bits(1440.f);
                gpu.vp_bits[4] = nvmtl_ws_float_bits(0.f);
                gpu.vp_bits[5] = nvmtl_ws_float_bits(1.f);
                gpu.emitted_cmds++;
            }
            const uint32_t sc_x = (q < 30u) ? 0u : 64u;
            if (nvmtl_ws_enc_set_scissor(enc, sc_x, 0u, 2560u - sc_x, 1440u)) {
                gpu.sc[0] = sc_x; gpu.sc[1] = 0u; gpu.sc[2] = 2560u - sc_x; gpu.sc[3] = 1440u;
                gpu.emitted_cmds++;
            }
            if (nvmtl_ws_enc_set_cull(enc, 0)) {
                gpu.cull = 0;
                gpu.emitted_cmds++;
            }
            const void *sv = (const void *)(uintptr_t)bk->view_handle;
            if (nvmtl_ws_enc_set_texture(enc, NVMTL_WS_STAGE_FRAGMENT, 0u, bk, sv, NULL, 1ull, 0u)) {
                gpu.tex_sv[NVMTL_WS_STAGE_FRAGMENT][0] = sv;
                gpu.emitted_cmds++;
            }
            if (nvmtl_ws_enc_set_sampler(enc, NVMTL_WS_STAGE_FRAGMENT, 0u, samplers[sid], samplers[sid], 0.f, 1000.f)) {
                gpu.samp_vk[NVMTL_WS_STAGE_FRAGMENT][0] = samplers[sid];
                gpu.samp_lo[NVMTL_WS_STAGE_FRAGMENT][0] = nvmtl_ws_float_bits(0.f);
                gpu.samp_hi[NVMTL_WS_STAGE_FRAGMENT][0] = nvmtl_ws_float_bits(1000.f);
                gpu.emitted_cmds++;
            }
            if (nvmtl_ws_enc_set_buffer(enc, NVMTL_WS_STAGE_VERTEX, 0u, vbuf, vbuf, 0ull, 65536ull)) {
                gpu.buf_vk[NVMTL_WS_STAGE_VERTEX][0] = vbuf;
                gpu.buf_off[NVMTL_WS_STAGE_VERTEX][0] = 0ull;
                gpu.buf_size[NVMTL_WS_STAGE_VERTEX][0] = 65536ull;
                gpu.emitted_cmds++;
            }
            if (nvmtl_ws_enc_set_buffer(enc, NVMTL_WS_STAGE_FRAGMENT, 0u, fbuf, fbuf, 0ull, 65536ull)) {
                gpu.buf_vk[NVMTL_WS_STAGE_FRAGMENT][0] = fbuf;
                gpu.buf_off[NVMTL_WS_STAGE_FRAGMENT][0] = 0ull;
                gpu.buf_size[NVMTL_WS_STAGE_FRAGMENT][0] = 65536ull;
                gpu.emitted_cmds++;
            }

            /* 4. Small per-quad staging allocation (vertex/uniform bytes) */
            float *quad_bytes = (float *)nvmtl_ws_scratch_alloc(&scratch, 64u, 16u);
            if (quad_bytes) {
                quad_bytes[0] = (float)q;
                quad_bytes[1] = (float)f;
            }

            /* 5. Draw submission (24.4% audit hotspot) */
            if (nvmtl_ws_enc_set_topology(enc, 3u)) {
                gpu.topo = 3u;
                gpu.emitted_cmds++;
            }
            mock_gpu_record_draw(&gpu);
        }

        nvmtl_ws_enc_pool_release(&enc_pool, enc);
    }
    const uint64_t t1 = now_ns();

    bench_result res;
    memset(&res, 0, sizeof res);
    res.total_ms = (double)(t1 - t0) / 1e6;
    res.ns_per_frame = (double)(t1 - t0) / (double)frames;
    res.draw_digest = gpu.draw_digest;
    res.emitted_cmds = gpu.emitted_cmds;
    res.view_creates = view_creates;
    nvmtl_ws_hotpath_stats_snapshot(&res.stats);

    nvmtl_ws_scratch_destroy(&scratch);
    nvmtl_ws_enc_pool_destroy(&enc_pool);
    nvmtl_ws_sampler_cache_destroy(&samp_cache);
    nvmtl_ws_surf_cache_destroy(&surf_cache);
    return res;
}

static void run_benchmark_ab(int bench_only) {
    const uint32_t frames = bench_only ? 2000u : 500u;
    const uint32_t quads = 40u;

    /* Warmup */
    (void)run_ws_120hz_bench(0, 50u, quads);
    (void)run_ws_120hz_bench(1, 50u, quads);

    bench_result r0 = run_ws_120hz_bench(0, frames, quads);
    bench_result r1 = run_ws_120hz_bench(1, frames, quads);

    CHECK(r0.draw_digest == r1.draw_digest, "benchmark OPT=0 and OPT=1 produce identical draw digest");
    CHECK(r1.emitted_cmds < r0.emitted_cmds, "benchmark OPT=1 reduces emitted driver commands");
    CHECK(r1.view_creates < r0.view_creates, "benchmark OPT=1 eliminates redundant view creations");

    const double pct_cpu = r0.ns_per_frame > 0.0
        ? (1.0 - (r1.ns_per_frame / r0.ns_per_frame)) * 100.0
        : 0.0;
    const double pct_cmds = r0.emitted_cmds > 0u
        ? (1.0 - ((double)r1.emitted_cmds / (double)r0.emitted_cmds)) * 100.0
        : 0.0;
    const double surf_hit_pct = r1.stats.surf_lookups > 0u
        ? (100.0 * (double)r1.stats.surf_hits / (double)r1.stats.surf_lookups)
        : 0.0;
    const double pipe_elide_pct = r1.stats.pipe_calls > 0u
        ? (100.0 * (double)r1.stats.pipe_elided / (double)r1.stats.pipe_calls)
        : 0.0;
    const double vp_elide_pct = r1.stats.viewport_calls > 0u
        ? (100.0 * (double)r1.stats.viewport_elided / (double)r1.stats.viewport_calls)
        : 0.0;
    const double sc_elide_pct = r1.stats.scissor_calls > 0u
        ? (100.0 * (double)r1.stats.scissor_elided / (double)r1.stats.scissor_calls)
        : 0.0;
    const double topo_elide_pct = r1.stats.topo_calls > 0u
        ? (100.0 * (double)r1.stats.topo_elided / (double)r1.stats.topo_calls)
        : 0.0;
    const double samp_elide_pct = r1.stats.sampler_bind_calls > 0u
        ? (100.0 * (double)r1.stats.sampler_bind_elided / (double)r1.stats.sampler_bind_calls)
        : 0.0;
    const double buf_elide_pct = r1.stats.buf_bind_calls > 0u
        ? (100.0 * (double)r1.stats.buf_bind_elided / (double)r1.stats.buf_bind_calls)
        : 0.0;

    printf("WS_HOTPATH_BENCH frames=%u quads=%u\n", frames, quads);
    printf("  OPT=0 (baseline): %.1f ns/frame (total %.2f ms), emitted_cmds=%" PRIu64 ", view_creates=%" PRIu64 "\n",
           r0.ns_per_frame, r0.total_ms, r0.emitted_cmds, r0.view_creates);
    printf("  OPT=1 (hotpath):  %.1f ns/frame (total %.2f ms), emitted_cmds=%" PRIu64 ", view_creates=%" PRIu64 "\n",
           r1.ns_per_frame, r1.total_ms, r1.emitted_cmds, r1.view_creates);
    printf("  DELTA: cpu_reduction=%.1f%%, cmd_elision=%.1f%%, surf_hit=%.1f%%, "
           "pipe_elide=%.1f%%, vp_elide=%.1f%%, sc_elide=%.1f%%, topo_elide=%.1f%%, "
           "samp_elide=%.1f%%, buf_elide=%.1f%%, scratch_inline=%" PRIu64 "/%" PRIu64 ", pool_hits=%" PRIu64 "/%" PRIu64 "\n",
           pct_cpu, pct_cmds, surf_hit_pct,
           pipe_elide_pct, vp_elide_pct, sc_elide_pct, topo_elide_pct,
           samp_elide_pct, buf_elide_pct,
           r1.stats.scratch_inline_allocs,
           r1.stats.scratch_inline_allocs + r1.stats.scratch_heap_allocs,
           r1.stats.pool_hits, r1.stats.pool_acquires);
}

int main(int argc, char **argv) {
    int bench_only = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--bench") == 0) bench_only = 1;
    }

    if (!bench_only) {
        test_kill_switch();
        test_surf_cache_strict_validation();
        test_bounded_memory_caps();
        test_scratch_arena();
        test_functional_equivalence();
        test_multithreaded_stress();
    }

    run_benchmark_ab(bench_only);

    /* Ensure global default pool has no lingering leaks on shutdown */
    nvmtl_ws_enc_pool_drain(nvmtl_ws_default_enc_pool());
    nvmtl_ws_hotpath_set_enabled_override(-1);

    if (g_failures > 0) {
        fprintf(stderr, "test_ws_hotpath: FAILED (%d failures out of %d checks)\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_ws_hotpath: OK (%d checks passed, 0 failures)\n", g_checks);
    return 0;
}
