/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * test_native_icb_query.c - Strictly offline ASan + UBSan test suite for
 * Item 190 (P8-5): Native Metal Indirect Command Buffer (nvmtl_native_icb.*)
 * and GFX11 Occlusion / Timestamp / Pipeline-Stat Query Foundation
 * (nvmtl_native_query.*).
 *
 * Zero live GPU submissions, zero IOKit calls, synthetic MIT fixtures only.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_native_icb.h"
#include "nvmtl_native_query.h"

static uint32_t g_checks = 0u;
static uint32_t g_failures = 0u;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));  \
        }                                                                      \
    } while (0)

/* ---- GFX11 PM4 Type-3 packet decoder / walker for verification ------------------------------------------------- */

typedef struct {
    uint32_t total_packets;
    uint32_t draw_auto_count;
    uint32_t draw_index2_count;
    uint32_t num_instances_count;
    uint32_t dispatch_direct_count;
    uint32_t dispatch_indirect_count;
    uint32_t event_write_count;
    uint32_t acquire_mem_count;
    uint32_t release_mem_count;
    uint32_t copy_data_count;
    uint32_t set_sh_reg_count;
    uint32_t set_ctx_reg_count;
    uint32_t set_ucfg_reg_count;
    uint32_t set_ucfg_idx_count;
    uint32_t cs_partial_flush_count;
    uint32_t zpass_done_count;
    uint32_t pipelinestat_count;
    uint32_t last_draw_count;
    uint32_t last_draw_init;
    uint32_t last_instance_count;
    uint32_t last_dispatch_grid[3];
    uint32_t last_dispatch_init;
    uint64_t last_indirect_va;
    uint64_t last_ibo_va;
    uint32_t last_ibo_max;
    uint32_t last_release_w1;
    uint32_t last_release_w2;
    uint64_t last_release_va;
    uint64_t last_event_va;
    uint32_t last_db_count_ctrl;
    uint64_t last_copy_src;
    uint64_t last_copy_dst;
} decoded_pm4_summary;

static int decode_and_validate_pm4(const uint32_t *dwords, size_t count, decoded_pm4_summary *out)
{
    memset(out, 0, sizeof(*out));
    size_t pos = 0u;
    while (pos < count) {
        uint32_t hdr = dwords[pos];
        uint32_t type = (hdr >> 30) & 0x3u;
        if (type != 3u) return 0;
        uint32_t op = (hdr >> 8) & 0xFFu;
        uint32_t payload = ((hdr >> 16) & 0x3FFFu) + 1u;
        if (pos + 1u + (size_t)payload > count) return 0;

        const uint32_t *p = &dwords[pos + 1u];
        out->total_packets++;

        switch (op) {
        case NVMTL_ICB_PKT3_OP_DRAW_INDEX_AUTO:
            if (payload != 2u) return 0;
            out->draw_auto_count++;
            out->last_draw_count = p[0];
            out->last_draw_init = p[1];
            break;
        case NVMTL_ICB_PKT3_OP_DRAW_INDEX_2:
            if (payload != 5u) return 0;
            out->draw_index2_count++;
            out->last_ibo_max = p[0];
            out->last_ibo_va = (uint64_t)p[1] | ((uint64_t)p[2] << 32);
            out->last_draw_count = p[3];
            out->last_draw_init = p[4];
            break;
        case NVMTL_ICB_PKT3_OP_NUM_INSTANCES:
            if (payload != 1u) return 0;
            out->num_instances_count++;
            out->last_instance_count = p[0];
            break;
        case NVMTL_ICB_PKT3_OP_DISPATCH_DIRECT:
            if (payload != 4u || hdr != NVMTL_ICB_PKT3_DISPATCH_DIRECT_HDR) return 0;
            out->dispatch_direct_count++;
            out->last_dispatch_grid[0] = p[0];
            out->last_dispatch_grid[1] = p[1];
            out->last_dispatch_grid[2] = p[2];
            out->last_dispatch_init = p[3];
            break;
        case NVMTL_ICB_PKT3_OP_DISPATCH_INDIRECT:
            if (payload != 3u || hdr != NVMTL_ICB_PKT3_DISPATCH_INDIRECT_HDR) return 0;
            out->dispatch_indirect_count++;
            out->last_indirect_va = (uint64_t)p[0] | ((uint64_t)p[1] << 32);
            out->last_dispatch_init = p[2];
            break;
        case NVMTL_ICB_PKT3_OP_EVENT_WRITE:
            out->event_write_count++;
            if (payload == 1u && p[0] == NVMTL_ICB_EVENT_CS_PARTIAL_FLUSH) {
                out->cs_partial_flush_count++;
            } else if (payload == 3u && p[0] == NVMTL_QUERY_EVENT_WORD_ZPASS_DONE) {
                out->zpass_done_count++;
                out->last_event_va = (uint64_t)p[1] | ((uint64_t)p[2] << 32);
            } else if (payload == 3u && p[0] == NVMTL_QUERY_EVENT_WORD_PIPELINESTAT) {
                out->pipelinestat_count++;
                out->last_event_va = (uint64_t)p[1] | ((uint64_t)p[2] << 32);
            } else {
                return 0;
            }
            break;
        case NVMTL_ICB_PKT3_OP_ACQUIRE_MEM:
            if (payload != 7u) return 0;
            out->acquire_mem_count++;
            break;
        case NVMTL_QUERY_PKT3_OP_RELEASE_MEM:
            if (payload != 7u) return 0;
            /* Never allow PWS_ENABLE=1 merged with DATA_SEL != 0 */
            if ((p[0] & (1u << 31)) != 0u && (p[1] & (0x7u << 29)) != 0u) return 0;
            out->release_mem_count++;
            out->last_release_w1 = p[0];
            out->last_release_w2 = p[1];
            out->last_release_va = (uint64_t)p[2] | ((uint64_t)p[3] << 32);
            break;
        case NVMTL_QUERY_PKT3_OP_COPY_DATA:
            if (payload != 5u || hdr != NVMTL_QUERY_PKT3_COPY_DATA_N5) return 0;
            out->copy_data_count++;
            out->last_copy_src = (uint64_t)p[1] | ((uint64_t)p[2] << 32);
            out->last_copy_dst = (uint64_t)p[3] | ((uint64_t)p[4] << 32);
            break;
        case NVMTL_ICB_PKT3_OP_SET_SH_REG:
            if (payload < 2u) return 0;
            /* Never touch legacy GFX6-10 VS register 0xB120 (SH idx 0x48) */
            if (p[0] == ((0xB120u - 0xB000u) >> 2)) return 0;
            out->set_sh_reg_count++;
            break;
        case NVMTL_QUERY_PKT3_OP_SET_CONTEXT_REG:
            if (payload < 2u) return 0;
            out->set_ctx_reg_count++;
            if (p[0] == NVMTL_QUERY_CTX_IDX(NVMTL_QUERY_R_DB_COUNT_CONTROL)) {
                out->last_db_count_ctrl = p[1];
            }
            break;
        case NVMTL_ICB_PKT3_OP_SET_UCONFIG_REG:
            if (payload < 2u) return 0;
            out->set_ucfg_reg_count++;
            break;
        case NVMTL_ICB_PKT3_OP_SET_UCONFIG_REG_IDX:
            if (payload != 2u) return 0;
            out->set_ucfg_idx_count++;
            break;
        default:
            return 0;
        }
        pos += 1u + (size_t)payload;
    }
    return 1;
}

/* ---- Part 1: ICB Tests ----------------------------------------------------------------------------------------- */

static void test_icb_creation_and_bounds(void)
{
    nvmtl_native_icb *icb = NULL;
    nvmtl_icb_descriptor desc;
    memset(&desc, 0, sizeof(desc));

    /* Reject NULL args & zero command_types / zero count */
    CHECK(nvmtl_icb_create(NULL, &icb) == NVMTL_ICB_ERR_ARG, "icb null desc rejected");
    CHECK(nvmtl_icb_create(&desc, NULL) == NVMTL_ICB_ERR_ARG, "icb null out rejected");
    CHECK(nvmtl_icb_create(&desc, &icb) == NVMTL_ICB_ERR_ARG, "icb zero command_types rejected");

    desc.command_types = 1u << 30;
    desc.max_command_count = 4u;
    CHECK(nvmtl_icb_create(&desc, &icb) == NVMTL_ICB_ERR_ARG, "icb unknown command_types rejected");

    desc.command_types = NVMTL_ICB_CMD_TYPE_DRAW;
    desc.max_command_count = 0u;
    CHECK(nvmtl_icb_create(&desc, &icb) == NVMTL_ICB_ERR_RANGE, "icb max_command_count=0 rejected");

    desc.max_command_count = NVMTL_ICB_MAX_COMMANDS + 1u;
    CHECK(nvmtl_icb_create(&desc, &icb) == NVMTL_ICB_ERR_RANGE, "icb max_command_count > cap rejected");

    /* Reject non-zero bind counts when inherit_buffers=1 */
    desc.max_command_count = 8u;
    desc.inherit_buffers = 1u;
    desc.max_vertex_buffer_bind_count = 2u;
    CHECK(nvmtl_icb_create(&desc, &icb) == NVMTL_ICB_ERR_INHERIT, "icb inherit_buffers + bind count rejected");

    /* Reject kernel buffer binds on render-only ICB */
    desc.inherit_buffers = 0u;
    desc.max_vertex_buffer_bind_count = 0u;
    desc.max_kernel_buffer_bind_count = 1u;
    CHECK(nvmtl_icb_create(&desc, &icb) == NVMTL_ICB_ERR_ARG, "icb kernel binds on render-only rejected");

    /* Reject bind counts exceeding NVMTL_ICB_MAX_BUFFER_BINDS */
    desc.max_kernel_buffer_bind_count = 0u;
    desc.max_vertex_buffer_bind_count = NVMTL_ICB_MAX_BUFFER_BINDS + 1u;
    CHECK(nvmtl_icb_create(&desc, &icb) == NVMTL_ICB_ERR_RANGE, "icb vertex bind count > max rejected");

    /* Valid render ICB */
    desc.command_types = NVMTL_ICB_CMD_TYPE_DRAW | NVMTL_ICB_CMD_TYPE_DRAW_INDEXED;
    desc.max_command_count = 16u;
    desc.inherit_pipeline_state = 0u;
    desc.inherit_buffers = 0u;
    desc.max_vertex_buffer_bind_count = 4u;
    desc.max_fragment_buffer_bind_count = 2u;
    CHECK(nvmtl_icb_create(&desc, &icb) == NVMTL_ICB_OK && icb != NULL, "valid render ICB created");
    CHECK(nvmtl_icb_get_command_count(icb) == 16u, "icb command count == 16");
    CHECK(((uintptr_t)nvmtl_icb_get_slot(icb, 0u) % 16u) == 0u, "slot 0 is 16-byte aligned");
    CHECK(((uintptr_t)nvmtl_icb_get_slot(icb, 1u) % 16u) == 0u, "slot 1 is 16-byte aligned");
    CHECK(nvmtl_icb_get_slot(icb, 16u) == NULL, "OOB slot returns NULL");

    /* Range overflow check on reset_range */
    CHECK(nvmtl_icb_reset_range(icb, 15u, 2u) == NVMTL_ICB_ERR_RANGE, "reset_range OOB rejected");
    CHECK(nvmtl_icb_reset_range(icb, UINT32_MAX, 1u) == NVMTL_ICB_ERR_RANGE, "reset_range uint32 wrap rejected");
    CHECK(nvmtl_icb_reset_range(icb, 0u, 16u) == NVMTL_ICB_OK, "reset_range full valid range succeeds");

    nvmtl_icb_destroy(icb);
    nvmtl_icb_destroy(NULL);
}

static void test_icb_render_encode_optimize_emit(void)
{
    nvmtl_icb_descriptor desc;
    memset(&desc, 0, sizeof(desc));
    desc.command_types = NVMTL_ICB_CMD_TYPE_DRAW | NVMTL_ICB_CMD_TYPE_DRAW_INDEXED;
    desc.max_command_count = 8u;
    desc.inherit_pipeline_state = 0u;
    desc.inherit_buffers = 0u;
    desc.max_vertex_buffer_bind_count = 2u;
    desc.max_fragment_buffer_bind_count = 1u;

    nvmtl_native_icb *icb = NULL;
    CHECK(nvmtl_icb_create(&desc, &icb) == NVMTL_ICB_OK, "render ICB created");

    nvmtl_icb_pipeline_ref pipeA = {
        .pipeline_id = 0x101ull,
        .vs_isa_va = 0x0000001000000000ull,
        .ps_isa_va = 0x0000001000001000ull,
        .cs_isa_va = 0ull,
        .wave_size = 32u
    };
    nvmtl_icb_pipeline_ref pipeB = {
        .pipeline_id = 0x102ull,
        .vs_isa_va = 0xFFFF800000100000ull, /* canonical high half */
        .ps_isa_va = 0xFFFF800000102000ull,
        .cs_isa_va = 0ull,
        .wave_size = 32u
    };

    nvmtl_icb_buffer_bind vbufsA[2] = {
        { 0x0000002000000000ull, 0ull },
        { 0x0000002000010000ull, 64ull }
    };
    nvmtl_icb_buffer_bind fbufsA[1] = {
        { 0x0000002000020000ull, 16ull }
    };

    /* Slot 0: DRAW */
    nvmtl_icb_draw_params dp;
    memset(&dp, 0, sizeof(dp));
    dp.pipeline = &pipeA;
    dp.vertex_buffers = vbufsA;
    dp.vertex_buffer_count = 2u;
    dp.fragment_buffers = fbufsA;
    dp.fragment_buffer_count = 1u;
    dp.prim_type = NVMTL_ICB_PRIM_TRIANGLE;
    dp.vertex_start = 3u;
    dp.vertex_count = 36u;
    dp.instance_count = 2u;
    dp.base_instance = 5u;
    CHECK(nvmtl_icb_encode_draw(icb, 0u, &dp) == NVMTL_ICB_OK, "slot 0 DRAW encoded");

    /* Fail-closed checks: command mask, unaligned VA, missing pipeline, non-canonical VA, zero counts */
    nvmtl_icb_dispatch_params bad_disp;
    memset(&bad_disp, 0, sizeof(bad_disp));
    bad_disp.grid_or_threads[0] = 1u;
    bad_disp.grid_or_threads[1] = 1u;
    bad_disp.grid_or_threads[2] = 1u;
    bad_disp.tg_size[0] = 32u;
    bad_disp.tg_size[1] = 1u;
    bad_disp.tg_size[2] = 1u;
    CHECK(nvmtl_icb_encode_dispatch(icb, 1u, &bad_disp) == NVMTL_ICB_ERR_CMD_MASK,
          "dispatch rejected on render-only ICB");

    nvmtl_icb_draw_params bad_dp = dp;
    bad_dp.pipeline = NULL;
    CHECK(nvmtl_icb_encode_draw(icb, 1u, &bad_dp) == NVMTL_ICB_ERR_INHERIT,
          "missing pipeline rejected when inherit_pipeline_state=0");

    nvmtl_icb_pipeline_ref bad_pipe = pipeA;
    bad_pipe.vs_isa_va = 0x0000001000000004ull; /* not 256B aligned */
    bad_dp = dp;
    bad_dp.pipeline = &bad_pipe;
    CHECK(nvmtl_icb_encode_draw(icb, 1u, &bad_dp) == NVMTL_ICB_ERR_ALIGN,
          "unaligned vs_isa_va rejected");

    bad_pipe = pipeA;
    bad_pipe.vs_isa_va = 0x0000800000000000ull; /* non-canonical 48-bit hole */
    CHECK(nvmtl_icb_encode_draw(icb, 1u, &bad_dp) == NVMTL_ICB_ERR_ALIGN,
          "non-canonical 48-bit GPUVA rejected");

    bad_dp = dp;
    bad_dp.vertex_count = 0u;
    CHECK(nvmtl_icb_encode_draw(icb, 1u, &bad_dp) == NVMTL_ICB_ERR_ARG, "zero vertex_count rejected");

    /* Slot 1 stays EMPTY intentionally to test empty-slot skipping */
    CHECK(nvmtl_icb_get_slot(icb, 1u)->opcode == NVMTL_ICB_SLOT_EMPTY,
          "slot 1 remains EMPTY after failed encodes");

    /* Slot 2: DRAW with IDENTICAL pipeline, buffers, and prim_type -> should be elided! */
    dp.vertex_count = 72u;
    CHECK(nvmtl_icb_encode_draw(icb, 2u, &dp) == NVMTL_ICB_OK, "slot 2 redundant-state DRAW encoded");

    /* Slot 3: DRAW_INDEXED (UINT16) with SAME pipeline + buffers */
    nvmtl_icb_draw_indexed_params dip;
    memset(&dip, 0, sizeof(dip));
    dip.pipeline = &pipeA;
    dip.vertex_buffers = vbufsA;
    dip.vertex_buffer_count = 2u;
    dip.fragment_buffers = fbufsA;
    dip.fragment_buffer_count = 1u;
    dip.prim_type = NVMTL_ICB_PRIM_TRIANGLE;
    dip.index_type = NVMTL_ICB_INDEX_UINT16;
    dip.index_buffer_va = 0x0000003000000000ull;
    dip.index_buffer_offset = 6ull; /* 2-byte aligned for UINT16 */
    dip.index_buffer_max_indices = 128u;
    dip.index_count = 48u;
    dip.instance_count = 4u;
    dip.base_vertex = -2;
    dip.base_instance = 1u;
    CHECK(nvmtl_icb_encode_draw_indexed(icb, 3u, &dip) == NVMTL_ICB_OK, "slot 3 DRAW_INDEXED UINT16 encoded");

    /* Reject UINT32 IBO offset only 2-byte aligned */
    nvmtl_icb_draw_indexed_params bad_dip = dip;
    bad_dip.index_type = NVMTL_ICB_INDEX_UINT32;
    bad_dip.index_buffer_offset = 6ull;
    CHECK(nvmtl_icb_encode_draw_indexed(icb, 4u, &bad_dip) == NVMTL_ICB_ERR_ALIGN,
          "UINT32 IBO with 2B offset rejected");

    /* Slot 4: DRAW_INDEXED (UINT32) with pipeB (new pipeline) */
    dip.pipeline = &pipeB;
    dip.index_type = NVMTL_ICB_INDEX_UINT32;
    dip.index_buffer_offset = 16ull;
    dip.index_count = 96u;
    CHECK(nvmtl_icb_encode_draw_indexed(icb, 4u, &dip) == NVMTL_ICB_OK, "slot 4 DRAW_INDEXED UINT32 encoded");

    /* Slot 5: DRAW_INDEXED (UINT32) with pipeB -> redundant pipeline, buffers, prim, index type */
    CHECK(nvmtl_icb_encode_draw_indexed(icb, 5u, &dip) == NVMTL_ICB_OK, "slot 5 redundant DRAW_INDEXED encoded");

    /* Optimize range [0..6) */
    nvmtl_icb_opt_stats opt;
    CHECK(nvmtl_icb_optimize_range(icb, 0u, 6u, &opt) == NVMTL_ICB_OK, "optimize_range succeeded");
    CHECK(opt.slots_scanned == 6u, "opt scanned 6 slots");
    CHECK(opt.active_slots == 5u, "opt found 5 active slots");
    CHECK(opt.empty_slots == 1u, "opt found 1 empty slot");
    CHECK(opt.redundant_pipelines_elided == 3u, "opt elided 3 redundant pipelines (slots 2,3,5)");
    CHECK(opt.redundant_buffer_sets_elided == 8u, "opt elided 8 redundant V+F buffer sets (slots 2,3,4,5)");
    CHECK(opt.redundant_prim_types_elided == 4u, "opt elided 4 redundant prim types");
    CHECK(opt.redundant_index_types_elided == 1u, "opt elided 1 redundant index type (slot 5)");
    CHECK((nvmtl_icb_get_slot(icb, 2u)->opt_flags & NVMTL_ICB_OPT_SKIP_PIPELINE) != 0u,
          "slot 2 marked SKIP_PIPELINE");
    CHECK((nvmtl_icb_get_slot(icb, 4u)->opt_flags & NVMTL_ICB_OPT_SKIP_PIPELINE) == 0u,
          "slot 4 NOT marked SKIP_PIPELINE (pipeB change)");

    /* Emit GFX11 PM4 for range [0..6) */
    uint32_t pm4_storage[512];
    nvmtl_icb_pm4_buf pm4 = { pm4_storage, 512u, 0u };
    nvmtl_icb_inherited_state inh;
    memset(&inh, 0, sizeof(inh));
    inh.pass_kind = NVMTL_ICB_PASS_RENDER;

    nvmtl_icb_emit_stats est;
    CHECK(nvmtl_icb_emit_pm4_range(icb, 0u, 6u, &inh, &pm4, &est) == NVMTL_ICB_OK, "emit render PM4 succeeded");
    CHECK(est.slots_processed == 6u, "emitted 6 slots");
    CHECK(est.empty_slots_skipped == 1u, "skipped 1 empty slot");
    CHECK(est.draws_emitted == 2u, "2 DRAW_INDEX_AUTO emitted");
    CHECK(est.draws_indexed_emitted == 3u, "3 DRAW_INDEX_2 emitted");
    CHECK(est.pipeline_updates_emitted == 2u, "only 2 pipeline updates emitted (pipeA, pipeB)");
    CHECK(est.buffer_updates_emitted == 3u, "only 3 buffer bind updates emitted (2 VBO + 1 FBO once)");

    decoded_pm4_summary dec;
    CHECK(decode_and_validate_pm4(pm4.dwords, pm4.count_dwords, &dec) == 1,
          "decoded render ICB PM4 stream cleanly");
    CHECK(dec.draw_auto_count == 2u, "PM4 walker counted 2 DRAW_INDEX_AUTO");
    CHECK(dec.draw_index2_count == 3u, "PM4 walker counted 3 DRAW_INDEX_2");
    CHECK(dec.num_instances_count == 5u, "PM4 walker counted 5 NUM_INSTANCES");
    CHECK(dec.last_ibo_va == 0x0000003000000010ull, "last DRAW_INDEX_2 effective IBO VA accurate");
    CHECK(dec.last_ibo_max == 128u && dec.last_draw_count == 96u, "last DRAW_INDEX_2 counts accurate");
    CHECK(dec.last_draw_init == NVMTL_ICB_DI_SRC_SEL_DMA, "DRAW_INDEX_2 uses DI_SRC_SEL_DMA");
    CHECK(dec.set_ucfg_idx_count == 3u, "1 VGT_PRIMITIVE_TYPE + 2 VGT_INDEX_TYPE changes emitted");

    /* Atomic overflow check: buffer too small leaves count_dwords untouched */
    uint32_t tiny[8];
    nvmtl_icb_pm4_buf tiny_pm4 = { tiny, 8u, 2u };
    tiny[0] = 0xDEADBEEFu;
    tiny[1] = 0xCAFEBABEu;
    CHECK(nvmtl_icb_emit_pm4_range(icb, 0u, 6u, &inh, &tiny_pm4, &est) == NVMTL_ICB_ERR_OVERFLOW,
          "small PM4 buffer fails with ERR_OVERFLOW");
    CHECK(tiny_pm4.count_dwords == 2u && tiny[0] == 0xDEADBEEFu && tiny[1] == 0xCAFEBABEu,
          "overflow is atomic and preserves prior PM4 contents");

    /* Mixed queue rejection: render ICB emitted into COMPUTE pass fails closed */
    inh.pass_kind = NVMTL_ICB_PASS_COMPUTE;
    pm4.count_dwords = 0u;
    CHECK(nvmtl_icb_emit_pm4_range(icb, 0u, 6u, &inh, &pm4, &est) == NVMTL_ICB_ERR_MIXED_QUEUE,
          "render slots rejected in COMPUTE pass");
    CHECK(pm4.count_dwords == 0u, "mixed-queue rejection emits 0 dwords");

    /* Reset slots [2..4) and verify slots 2 and 3 become EMPTY */
    CHECK(nvmtl_icb_reset_range(icb, 2u, 2u) == NVMTL_ICB_OK, "reset_range [2..4) succeeded");
    CHECK(nvmtl_icb_get_slot(icb, 2u)->opcode == NVMTL_ICB_SLOT_EMPTY, "slot 2 now EMPTY");
    CHECK(nvmtl_icb_get_slot(icb, 3u)->opcode == NVMTL_ICB_SLOT_EMPTY, "slot 3 now EMPTY");
    CHECK(nvmtl_icb_get_slot(icb, 4u)->opcode == NVMTL_ICB_SLOT_DRAW_INDEXED, "slot 4 preserved");

    nvmtl_icb_destroy(icb);
}

static void test_icb_compute_and_inheritance(void)
{
    /* Compute ICB with inherited pipeline & buffers */
    nvmtl_icb_descriptor desc;
    memset(&desc, 0, sizeof(desc));
    desc.command_types = NVMTL_ICB_CMD_TYPE_CONCURRENT_DISPATCH |
                         NVMTL_ICB_CMD_TYPE_CONCURRENT_DISPATCH_THREADS;
    desc.max_command_count = 6u;
    desc.inherit_pipeline_state = 1u;
    desc.inherit_buffers = 1u;

    nvmtl_native_icb *icb = NULL;
    CHECK(nvmtl_icb_create(&desc, &icb) == NVMTL_ICB_OK, "inherited compute ICB created");

    nvmtl_icb_pipeline_ref cpipe = {
        .pipeline_id = 0x201ull,
        .cs_isa_va = 0x0000004000000000ull,
        .wave_size = 32u
    };
    nvmtl_icb_buffer_bind kbuf = { 0x0000005000000000ull, 0ull };

    nvmtl_icb_dispatch_params cp;
    memset(&cp, 0, sizeof(cp));
    cp.grid_or_threads[0] = 4u;
    cp.grid_or_threads[1] = 2u;
    cp.grid_or_threads[2] = 1u;
    cp.tg_size[0] = 64u;
    cp.tg_size[1] = 1u;
    cp.tg_size[2] = 1u;

    /* Overriding inherited pipeline or buffers MUST fail closed */
    cp.pipeline = &cpipe;
    CHECK(nvmtl_icb_encode_dispatch(icb, 0u, &cp) == NVMTL_ICB_ERR_INHERIT,
          "setting pipeline when inherit_pipeline_state=1 rejected");
    cp.pipeline = NULL;
    cp.kernel_buffers = &kbuf;
    cp.kernel_buffer_count = 1u;
    CHECK(nvmtl_icb_encode_dispatch(icb, 0u, &cp) == NVMTL_ICB_ERR_INHERIT,
          "setting kernel buffers when inherit_buffers=1 rejected");
    cp.kernel_buffers = NULL;
    cp.kernel_buffer_count = 0u;

    /* Exceeding GFX11 threadgroup invocations (>1024) rejected */
    cp.tg_size[0] = 64u;
    cp.tg_size[1] = 32u;
    CHECK(nvmtl_icb_encode_dispatch(icb, 0u, &cp) == NVMTL_ICB_ERR_ARG,
          "tg_size product 2048 > 1024 rejected");
    cp.tg_size[1] = 1u;

    /* Slot 0: direct workgroup dispatch */
    CHECK(nvmtl_icb_encode_dispatch(icb, 0u, &cp) == NVMTL_ICB_OK, "slot 0 direct dispatch encoded");

    /* Slot 1: dispatch threads (100 threads / 32 tg -> 4 workgroups, PARTIAL_TG_EN) */
    cp.use_thread_dims = 1;
    cp.grid_or_threads[0] = 100u;
    cp.grid_or_threads[1] = 1u;
    cp.grid_or_threads[2] = 1u;
    cp.tg_size[0] = 32u;
    CHECK(nvmtl_icb_encode_dispatch(icb, 1u, &cp) == NVMTL_ICB_OK, "slot 1 dispatch_threads encoded");

    /* Slot 2: MEC indirect dispatch (0xC0021602, 64-bit VA) */
    memset(&cp, 0, sizeof(cp));
    cp.indirect = 1;
    cp.tg_size[0] = 32u;
    cp.tg_size[1] = 1u;
    cp.tg_size[2] = 1u;
    cp.indirect_args_va = 0x0000006000001000ull;
    cp.indirect_args_offset = 16u;
    CHECK(nvmtl_icb_encode_dispatch(icb, 2u, &cp) == NVMTL_ICB_OK, "slot 2 indirect dispatch encoded");

    /* Emit without inherited pipeline MUST fail closed */
    uint32_t storage[256];
    nvmtl_icb_pm4_buf pm4 = { storage, 256u, 0u };
    nvmtl_icb_inherited_state inh;
    memset(&inh, 0, sizeof(inh));
    inh.pass_kind = NVMTL_ICB_PASS_COMPUTE;
    inh.has_pipeline = 0;
    nvmtl_icb_emit_stats est;
    CHECK(nvmtl_icb_emit_pm4_range(icb, 0u, 3u, &inh, &pm4, &est) == NVMTL_ICB_ERR_INHERIT,
          "emit with missing inherited pipeline rejected");

    /* Wave64 inherited compute pipeline rejected by Wave32 interlock */
    inh.has_pipeline = 1;
    inh.pipeline = cpipe;
    inh.pipeline.wave_size = 64u;
    CHECK(nvmtl_icb_emit_pm4_range(icb, 0u, 3u, &inh, &pm4, &est) == NVMTL_ICB_ERR_ARG,
          "wave64 compute pipeline rejected by Wave32 interlock");

    /* Valid emit with inter-dispatch barriers enabled */
    inh.pipeline.wave_size = 32u;
    inh.emit_compute_barriers = 1;
    CHECK(nvmtl_icb_emit_pm4_range(icb, 0u, 3u, &inh, &pm4, &est) == NVMTL_ICB_OK,
          "compute ICB emit with barriers succeeded");
    CHECK(est.dispatches_direct_emitted == 2u, "2 direct dispatches emitted");
    CHECK(est.dispatches_indirect_emitted == 1u, "1 indirect dispatch emitted");
    CHECK(est.barriers_emitted == 2u, "2 inter-dispatch MEC barriers emitted for 3 active slots");
    CHECK(est.pipeline_updates_emitted == 0u, "0 pipeline updates when inherited");

    decoded_pm4_summary dec;
    CHECK(decode_and_validate_pm4(pm4.dwords, pm4.count_dwords, &dec) == 1,
          "compute ICB PM4 stream decoded cleanly");
    CHECK(dec.dispatch_direct_count == 2u, "walker verified 2 DISPATCH_DIRECT (0xC0031502)");
    CHECK(dec.dispatch_indirect_count == 1u, "walker verified 1 DISPATCH_INDIRECT (0xC0021602)");
    CHECK(dec.cs_partial_flush_count == 2u && dec.acquire_mem_count == 2u,
          "walker verified 2 CS_PARTIAL_FLUSH + ACQUIRE_MEM barriers");
    CHECK(dec.last_indirect_va == 0x0000006000001010ull, "indirect dispatch effective VA exact");
    CHECK((dec.last_dispatch_init & NVMTL_ICB_INIT_CS_W32_EN) != 0u, "CS_W32_EN set on dispatch initiator");

    /* Mixed-pass ICB (created with both DRAW and DISPATCH): reject when range mixes render+compute */
    nvmtl_icb_destroy(icb);
    memset(&desc, 0, sizeof(desc));
    desc.command_types = NVMTL_ICB_CMD_TYPE_DRAW | NVMTL_ICB_CMD_TYPE_CONCURRENT_DISPATCH;
    desc.max_command_count = 4u;
    desc.inherit_pipeline_state = 1u;
    desc.inherit_buffers = 1u;
    CHECK(nvmtl_icb_create(&desc, &icb) == NVMTL_ICB_OK, "mixed-mask ICB created");

    nvmtl_icb_draw_params dp;
    memset(&dp, 0, sizeof(dp));
    dp.prim_type = NVMTL_ICB_PRIM_TRIANGLE;
    dp.vertex_count = 3u;
    dp.instance_count = 1u;
    CHECK(nvmtl_icb_encode_draw(icb, 0u, &dp) == NVMTL_ICB_OK, "mixed ICB slot 0 draw encoded");

    memset(&cp, 0, sizeof(cp));
    cp.grid_or_threads[0] = 1u;
    cp.grid_or_threads[1] = 1u;
    cp.grid_or_threads[2] = 1u;
    cp.tg_size[0] = 32u;
    cp.tg_size[1] = 1u;
    cp.tg_size[2] = 1u;
    CHECK(nvmtl_icb_encode_dispatch(icb, 1u, &cp) == NVMTL_ICB_OK, "mixed ICB slot 1 dispatch encoded");

    pm4.count_dwords = 0u;
    inh.pass_kind = NVMTL_ICB_PASS_RENDER;
    inh.pipeline.vs_isa_va = 0x0000001000000000ull;
    inh.pipeline.ps_isa_va = 0x0000001000001000ull;
    CHECK(nvmtl_icb_emit_pm4_range(icb, 0u, 2u, &inh, &pm4, &est) == NVMTL_ICB_ERR_MIXED_QUEUE,
          "mixed render+compute range rejected in render pass");

    inh.pass_kind = NVMTL_ICB_PASS_COMPUTE;
    CHECK(nvmtl_icb_emit_pm4_range(icb, 0u, 2u, &inh, &pm4, &est) == NVMTL_ICB_ERR_MIXED_QUEUE,
          "mixed render+compute range rejected in compute pass");

    nvmtl_icb_destroy(icb);
}

/* ---- Part 2: Occlusion Query Tests ----------------------------------------------------------------------------- */

static void test_occlusion_query_pm4_and_resolve(void)
{
    nvmtl_occlusion_heap heap;

    /* Invalid init checks */
    CHECK(nvmtl_occlusion_heap_init(&heap, 0ull, 4u, 4u, 0u) == NVMTL_QUERY_ERR_ALIGN,
          "occlusion zero VA rejected");
    CHECK(nvmtl_occlusion_heap_init(&heap, 0x1004ull, 4u, 4u, 0u) == NVMTL_QUERY_ERR_ALIGN,
          "occlusion non-8B-aligned VA rejected");
    CHECK(nvmtl_occlusion_heap_init(&heap, 0x0000800000000000ull, 4u, 4u, 0u) == NVMTL_QUERY_ERR_ALIGN,
          "occlusion non-canonical VA rejected");
    CHECK(nvmtl_occlusion_heap_init(&heap, 0x10000ull, 0u, 4u, 0u) == NVMTL_QUERY_ERR_RANGE,
          "occlusion 0 slots rejected");
    CHECK(nvmtl_occlusion_heap_init(&heap, 0x10000ull, 4u, 9u, 0u) == NVMTL_QUERY_ERR_ARG,
          "occlusion >8 RBs rejected");
    CHECK(nvmtl_occlusion_heap_init(&heap, 0x10000ull, 4u, 4u, 0x10u) == NVMTL_QUERY_ERR_ARG,
          "occlusion RB mask outside rb_count rejected");

    /* Valid Phoenix 4-RB heap (rb_count=0 defaults to 4, active_rb_mask=0 defaults to 0xF) */
    uint64_t base_va = 0x0000007000000000ull;
    CHECK(nvmtl_occlusion_heap_init(&heap, base_va, 8u, 0u, 0u) == NVMTL_QUERY_OK,
          "Phoenix 4-RB occlusion heap initialized");
    CHECK(heap.rb_count == 4u && heap.active_rb_mask == 0xFu && heap.slot_stride_bytes == 64u,
          "4-RB heap stride == 64 bytes, mask == 0xF");

    uint64_t bva = 0ull, eva = 0ull;
    CHECK(nvmtl_occlusion_slot_vas(&heap, 3u, &bva, &eva) == NVMTL_QUERY_OK, "slot 3 VAs computed");
    CHECK(bva == base_va + 3ull * 64ull && eva == bva + 8ull, "slot 3 begin/end VA layout exact");
    CHECK(nvmtl_occlusion_slot_vas(&heap, 8u, &bva, &eva) == NVMTL_QUERY_ERR_RANGE, "OOB slot rejected");

    /* Emit begin & end PM4 */
    uint32_t buf[32];
    nvmtl_query_pm4_buf pm4 = { buf, 32u, 0u };
    CHECK(nvmtl_occlusion_emit_begin_pm4(&heap, 3u, &pm4) == NVMTL_QUERY_OK, "emit begin occlusion PM4");
    CHECK(pm4.count_dwords == NVMTL_QUERY_OCCLUSION_BEGIN_DWORDS, "begin PM4 is 7 dwords");

    decoded_pm4_summary dec;
    CHECK(decode_and_validate_pm4(pm4.dwords, pm4.count_dwords, &dec) == 1, "begin PM4 valid");
    CHECK(dec.set_ctx_reg_count == 1u && dec.last_db_count_ctrl == NVMTL_QUERY_DB_COUNT_CONTROL_ENABLE,
          "begin sets DB_COUNT_CONTROL enable (PERFECT_ZPASS_COUNTS=1)");
    CHECK(dec.zpass_done_count == 1u && dec.last_event_va == bva, "begin emits ZPASS_DONE -> begin_va");

    CHECK(nvmtl_occlusion_emit_end_pm4(&heap, 3u, &pm4) == NVMTL_QUERY_OK, "emit end occlusion PM4");
    CHECK(pm4.count_dwords == 14u, "begin+end PM4 is 14 dwords");
    CHECK(decode_and_validate_pm4(pm4.dwords, pm4.count_dwords, &dec) == 1, "begin+end PM4 valid");
    CHECK(dec.zpass_done_count == 2u && dec.last_event_va == eva, "end emits ZPASS_DONE -> end_va");
    CHECK(dec.last_db_count_ctrl == NVMTL_QUERY_DB_COUNT_CONTROL_DISABLE,
          "end disables DB_COUNT_CONTROL");

    /* Synthesize 4-RB raw ZPASS_DONE begin/end pairs with bit 63 set */
    uint64_t raw_rbs[8];
    /* RB0: 100 -> 250 (+150) */
    raw_rbs[0] = NVMTL_QUERY_ZPASS_VALID_BIT | 100ull;
    raw_rbs[1] = NVMTL_QUERY_ZPASS_VALID_BIT | 250ull;
    /* RB1: 0 -> 0 (+0) */
    raw_rbs[2] = NVMTL_QUERY_ZPASS_VALID_BIT | 0ull;
    raw_rbs[3] = NVMTL_QUERY_ZPASS_VALID_BIT | 0ull;
    /* RB2: 63-bit wrap-around: (2^63 - 5) -> 10 => delta = 15 */
    raw_rbs[4] = NVMTL_QUERY_ZPASS_VALID_BIT | (NVMTL_QUERY_ZPASS_COUNT_MASK - 4ull);
    raw_rbs[5] = NVMTL_QUERY_ZPASS_VALID_BIT | 10ull;
    /* RB3: 500 -> 1000 (+500) */
    raw_rbs[6] = NVMTL_QUERY_ZPASS_VALID_BIT | 500ull;
    raw_rbs[7] = NVMTL_QUERY_ZPASS_VALID_BIT | 1000ull;

    uint64_t resolved = 0ull;
    CHECK(nvmtl_occlusion_resolve_slot(&heap, raw_rbs, sizeof(raw_rbs),
                                       NVMTL_VISIBILITY_COUNTING, &resolved) == NVMTL_QUERY_OK,
          "4-RB counting resolve succeeded");
    CHECK(resolved == (150ull + 0ull + 15ull + 500ull),
          "4-RB counting sum + 63-bit wrap-around exact (665)");

    CHECK(nvmtl_occlusion_resolve_slot(&heap, raw_rbs, sizeof(raw_rbs),
                                       NVMTL_VISIBILITY_BOOLEAN, &resolved) == NVMTL_QUERY_OK,
          "4-RB boolean resolve succeeded");
    CHECK(resolved == 1ull, "boolean mode returns 1 when count > 0");

    /* Zero delta -> boolean 0, counting 0 */
    uint64_t zero_rbs[8];
    for (int i = 0; i < 4; i++) {
        zero_rbs[i * 2 + 0] = NVMTL_QUERY_ZPASS_VALID_BIT | (uint64_t)(1000 + i);
        zero_rbs[i * 2 + 1] = NVMTL_QUERY_ZPASS_VALID_BIT | (uint64_t)(1000 + i);
    }
    CHECK(nvmtl_occlusion_resolve_slot(&heap, zero_rbs, sizeof(zero_rbs),
                                       NVMTL_VISIBILITY_BOOLEAN, &resolved) == NVMTL_QUERY_OK &&
          resolved == 0ull, "boolean mode returns 0 when all RBs have 0 delta");

    /* Missing valid bit on RB2 end MUST fail closed with ERR_NOT_READY */
    raw_rbs[5] &= ~NVMTL_QUERY_ZPASS_VALID_BIT;
    CHECK(nvmtl_occlusion_resolve_slot(&heap, raw_rbs, sizeof(raw_rbs),
                                       NVMTL_VISIBILITY_COUNTING, &resolved) == NVMTL_QUERY_ERR_NOT_READY,
          "missing bit 63 valid bit fails closed with ERR_NOT_READY");

    /* Partial active_rb_mask (RBs 0 and 3 active only) ignores missing bit on disabled RB2 */
    nvmtl_occlusion_heap partial_heap;
    CHECK(nvmtl_occlusion_heap_init(&partial_heap, base_va, 4u, 4u, 0x9u /* RB0 | RB3 */) == NVMTL_QUERY_OK,
          "partial RB mask heap initialized");
    CHECK(nvmtl_occlusion_resolve_slot(&partial_heap, raw_rbs, sizeof(raw_rbs),
                                       NVMTL_VISIBILITY_COUNTING, &resolved) == NVMTL_QUERY_OK &&
          resolved == 650ull, "disabled RB2 ignored when active_rb_mask=0x9 (sum=650)");

    /* Disabled visibility mode returns 0 even without inspecting hardware counters */
    CHECK(nvmtl_occlusion_resolve_slot(&heap, raw_rbs, sizeof(raw_rbs),
                                       NVMTL_VISIBILITY_DISABLED, &resolved) == NVMTL_QUERY_OK &&
          resolved == 0ull, "disabled visibility mode resolves to 0");
}

/* ---- Part 3: Timestamp & Pipeline-Stat Counter Sample Buffer Tests --------------------------------------------- */

static void test_timestamp_and_pipelinestat_buffer(void)
{
    nvmtl_counter_sample_buffer csb;
    uint64_t ts_va = 0x0000008000000000ull;
    uint64_t ps_va = 0x0000008000100000ull;

    /* Invalid init checks */
    CHECK(nvmtl_counter_buffer_init(&csb, 0ull, 16u, 0ull, 0ull, 0u) == NVMTL_QUERY_ERR_ALIGN,
          "zero timestamp VA rejected");
    CHECK(nvmtl_counter_buffer_init(&csb, ts_va + 4ull, 16u, 0ull, 0ull, 0u) == NVMTL_QUERY_ERR_ALIGN,
          "misaligned timestamp VA rejected");
    CHECK(nvmtl_counter_buffer_init(&csb, ts_va, 0u, 0ull, 0ull, 0u) == NVMTL_QUERY_ERR_RANGE,
          "zero timestamp slot count rejected");
    CHECK(nvmtl_counter_buffer_init(&csb, ts_va, 16u, 0ull, ps_va, 0u) == NVMTL_QUERY_ERR_ARG,
          "non-zero pipelinestat VA with 0 slots rejected");

    /* Valid Phoenix 100 MHz timestamp + pipelinestat buffer */
    CHECK(nvmtl_counter_buffer_init(&csb, ts_va, 32u, 0ull, ps_va, 8u) == NVMTL_QUERY_OK,
          "counter sample buffer initialized");
    CHECK(csb.gpu_clock_hz == NVMTL_QUERY_PHOENIX_CLOCK_HZ, "default clock is 100 MHz");

    /* Emit GFX timestamp (BOTTOM_OF_PIPE_TS) + Compute timestamp (CS_DONE) */
    uint32_t storage[64];
    nvmtl_query_pm4_buf pm4 = { storage, 64u, 0u };
    decoded_pm4_summary dec;

    CHECK(nvmtl_counter_emit_timestamp_pm4(&csb, NVMTL_QUERY_QUEUE_GFX, 5u, &pm4) == NVMTL_QUERY_OK,
          "emit GFX timestamp PM4");
    CHECK(pm4.count_dwords == 8u, "GFX timestamp RELEASE_MEM is 8 dwords");
    CHECK(decode_and_validate_pm4(pm4.dwords, pm4.count_dwords, &dec) == 1, "GFX timestamp PM4 valid");
    CHECK(dec.last_release_w1 == NVMTL_QUERY_W1_BOTTOM_OF_PIPE_TS, "GFX uses BOTTOM_OF_PIPE_TS (0x528)");
    CHECK(dec.last_release_w2 == NVMTL_QUERY_W2_DATA_SEL_TIMESTAMP, "DATA_SEL=TIMESTAMP (0x60000000)");
    CHECK(dec.last_release_va == ts_va + 5ull * 8ull, "GFX timestamp target VA exact");

    CHECK(nvmtl_counter_emit_timestamp_pm4(&csb, NVMTL_QUERY_QUEUE_COMPUTE, 6u, &pm4) == NVMTL_QUERY_OK,
          "emit Compute timestamp PM4");
    CHECK(pm4.count_dwords == 16u, "GFX+Compute timestamps = 16 dwords");
    CHECK(decode_and_validate_pm4(pm4.dwords, pm4.count_dwords, &dec) == 1, "Compute timestamp PM4 valid");
    CHECK(dec.last_release_w1 == NVMTL_QUERY_W1_CS_DONE, "Compute uses CS_DONE (0x62F, no GCR)");
    CHECK(dec.last_release_va == ts_va + 6ull * 8ull, "Compute timestamp target VA exact");

    /* Pipeline stats PM4: GFX succeeds, Compute fails ERR_DOMAIN */
    CHECK(nvmtl_counter_emit_pipelinestat_pm4(&csb, NVMTL_QUERY_QUEUE_COMPUTE, 0u, 0, &pm4) ==
          NVMTL_QUERY_ERR_DOMAIN, "pipelinestat on compute queue fails closed");
    CHECK(nvmtl_counter_emit_pipelinestat_pm4(&csb, NVMTL_QUERY_QUEUE_GFX, 2u, 0, &pm4) == NVMTL_QUERY_OK,
          "pipelinestat begin emitted on GFX");
    CHECK(nvmtl_counter_emit_pipelinestat_pm4(&csb, NVMTL_QUERY_QUEUE_GFX, 2u, 1, &pm4) == NVMTL_QUERY_OK,
          "pipelinestat end emitted on GFX");
    CHECK(decode_and_validate_pm4(pm4.dwords, pm4.count_dwords, &dec) == 1, "pipelinestat PM4 valid");
    CHECK(dec.pipelinestat_count == 2u, "2 SAMPLE_PIPELINESTAT EVENT_WRITE packets decoded");
    CHECK(dec.last_event_va == ps_va + 2ull * 176ull + 88ull, "pipelinestat end VA exact");

    /* COPY_DATA 64-bit packet verification */
    uint64_t copy_dst = 0x0000009000000000ull;
    CHECK(nvmtl_query_emit_copy_data64_pm4(ts_va + 40ull, copy_dst, &pm4) == NVMTL_QUERY_OK,
          "COPY_DATA64 emitted");
    CHECK(decode_and_validate_pm4(pm4.dwords, pm4.count_dwords, &dec) == 1, "COPY_DATA64 PM4 valid");
    CHECK(dec.copy_data_count == 1u && dec.last_copy_src == ts_va + 40ull && dec.last_copy_dst == copy_dst,
          "COPY_DATA64 src/dst VAs exact");
    CHECK(nvmtl_query_emit_copy_data64_pm4(ts_va + 4ull, copy_dst, &pm4) == NVMTL_QUERY_ERR_ALIGN,
          "unaligned COPY_DATA64 VA rejected");

    /* 128-bit tick-to-ns math without overflow:
     * 100 MHz -> 1 tick = 10 ns.
     * Large tick value 1,000,000,000,000,000 (10^15 ticks = 10^16 ns) would overflow 64-bit (10^15 * 10^9 = 10^24 > 2^64). */
    uint64_t ns = 0ull;
    CHECK(nvmtl_query_ticks_to_ns(1000000000000000ull, 100000000ull, &ns) == NVMTL_QUERY_OK &&
          ns == 10000000000000000ull, "128-bit 100MHz conversion avoids 64-bit multiply overflow");

    /* Arbitrary non-power-of-10 clock: 27 MHz (37.037... ns/tick), 27,000,000 ticks == 1,000,000,000 ns */
    CHECK(nvmtl_query_ticks_to_ns(27000000ull, 27000000ull, &ns) == NVMTL_QUERY_OK &&
          ns == 1000000000ull, "27 MHz arbitrary clock exact 1s conversion");

    /* Overflow detection: result >= UINT64_MAX returns ERR_OVERFLOW */
    CHECK(nvmtl_query_ticks_to_ns(UINT64_MAX / 2ull, 100000000ull, &ns) == NVMTL_QUERY_ERR_OVERFLOW,
          "ticks_to_ns overflowing UINT64_MAX fails closed");

    /* Timestamp resolution with calibration anchor & sentinel propagation */
    uint64_t raw_ticks[6] = {
        0ull,                        /* unsampled -> MTLCounterErrorValue */
        NVMTL_COUNTER_ERROR_VALUE,   /* explicit error -> MTLCounterErrorValue */
        1000000ull,                  /* anchor tick (10 ms at 100 MHz) */
        1000500ull,                  /* +500 ticks = +5000 ns */
        999000ull,                   /* -1000 ticks = -10000 ns (pre-anchor) */
        100000ull                    /* -900000 ticks = -9 ms -> underflows cpu_ns_0=5ms -> error sentinel */
    };
    uint64_t resolved[6] = { 0 };
    nvmtl_clock_calibration calib = {
        .calibrated = 1,
        .cpu_ns_0 = 5000000ull,      /* 5 ms */
        .gpu_tick_0 = 1000000ull
    };
    CHECK(nvmtl_query_resolve_timestamps(&csb, raw_ticks, 6u, &calib, resolved) == NVMTL_QUERY_OK,
          "calibrated timestamp resolution succeeded");
    CHECK(resolved[0] == NVMTL_COUNTER_ERROR_VALUE, "unsampled tick 0 resolves to UINT64_MAX");
    CHECK(resolved[1] == NVMTL_COUNTER_ERROR_VALUE, "sentinel tick resolves to UINT64_MAX");
    CHECK(resolved[2] == 5000000ull, "anchor tick resolves to exact cpu_ns_0");
    CHECK(resolved[3] == 5005000ull, "forward calibrated delta exact (+5000 ns)");
    CHECK(resolved[4] == 4990000ull, "backward pre-anchor calibrated delta exact (-10000 ns)");
    CHECK(resolved[5] == NVMTL_COUNTER_ERROR_VALUE, "underflowing pre-anchor timestamp resolves to UINT64_MAX");

    /* Uncalibrated raw resolution */
    CHECK(nvmtl_query_resolve_timestamps(&csb, raw_ticks, 4u, NULL, resolved) == NVMTL_QUERY_OK,
          "uncalibrated timestamp resolution succeeded");
    CHECK(resolved[0] == NVMTL_COUNTER_ERROR_VALUE && resolved[1] == NVMTL_COUNTER_ERROR_VALUE,
          "uncalibrated sentinels preserved");
    CHECK(resolved[2] == 10000000ull && resolved[3] == 10005000ull,
          "uncalibrated 100 MHz ticks->ns exact");

    /* Pipeline statistics diff resolution including 64-bit wrap-around */
    uint64_t pstat_pair[NVMTL_QUERY_PIPELINESTAT_COUNTERS * 2u];
    memset(pstat_pair, 0, sizeof(pstat_pair));
    for (uint32_t i = 0u; i < NVMTL_QUERY_PIPELINESTAT_COUNTERS; i++) {
        pstat_pair[i] = 1000ull + (uint64_t)i * 10ull;
        pstat_pair[NVMTL_QUERY_PIPELINESTAT_COUNTERS + i] = 1000ull + (uint64_t)i * 10ull + (uint64_t)(i + 1u) * 7ull;
    }
    /* Force 64-bit wrap-around on VS_INVOCATIONS */
    pstat_pair[NVMTL_PSTAT_VS_INVOCATIONS] = UINT64_MAX - 9ull;
    pstat_pair[NVMTL_QUERY_PIPELINESTAT_COUNTERS + NVMTL_PSTAT_VS_INVOCATIONS] = 90ull;

    uint64_t pstat_deltas[NVMTL_QUERY_PIPELINESTAT_COUNTERS];
    CHECK(nvmtl_query_resolve_pipelinestat(pstat_pair, sizeof(pstat_pair), pstat_deltas) == NVMTL_QUERY_OK,
          "pipelinestat diff resolution succeeded");
    CHECK(pstat_deltas[NVMTL_PSTAT_PS_INVOCATIONS] == 7ull, "PS_INVOCATIONS delta exact");
    CHECK(pstat_deltas[NVMTL_PSTAT_VS_INVOCATIONS] == 100ull, "VS_INVOCATIONS 64-bit wrap delta exact (100)");
    CHECK(pstat_deltas[NVMTL_PSTAT_CS_INVOCATIONS] == 77ull, "CS_INVOCATIONS delta exact");
    CHECK(nvmtl_query_resolve_pipelinestat(pstat_pair, 100u, pstat_deltas) == NVMTL_QUERY_ERR_RANGE,
          "truncated pipelinestat buffer rejected");
}

int main(void)
{
    test_icb_creation_and_bounds();
    test_icb_render_encode_optimize_emit();
    test_icb_compute_and_inheritance();
    test_occlusion_query_pm4_and_resolve();
    test_timestamp_and_pipelinestat_buffer();

    printf("test_native_icb_query: %u checks, %u failures\n", g_checks, g_failures);
    return (g_failures == 0u) ? 0 : 1;
}
