/*
 * Copyright (c) 2026 NullArc Contributors
 * SPDX-License-Identifier: MIT
 *
 * Item 334 standalone C ABI link consumer. Links only against the built
 * libnullarc_native_sync.dylib (no driver/Vulkan/LLVM libraries) and drives
 * one injected success lifecycle through the public headers.
 */
#include "nullarc_native_sync.h"
#include "nullarc_native_sync_g2.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    int retired;
    nullarc_native_resource_handle handle;
    nullarc_native_submission_state state;
    nullarc_native_reason reason;
} link_ctx;

static void link_retire(void *ctx, nullarc_native_resource_handle h,
                        const nullarc_native_retirement *info)
{
    link_ctx *c = (link_ctx *)ctx;
    c->retired++;
    c->handle = h;
    c->state = info->state;
    c->reason = info->reason;
}

int main(void)
{
    link_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));

    nullarc_native_sync_config cfg;
    nullarc_native_sync_config_init(&cfg);
    cfg.ops.ctx = &ctx;
    cfg.ops.resource_retire = link_retire;
    nullarc_native_sync *sync = nullarc_native_sync_create(&cfg);
    if (!sync) return 10;

    const nullarc_native_resource_handle res = nullarc_native_resource_handle_make(3u, 9u);
    nullarc_native_submit_desc desc;
    nullarc_native_submit_desc_init(&desc);
    desc.queue_id = 7u;
    desc.resources = &res;
    desc.resource_count = 1u;

    nullarc_native_submission_id id;
    if (nullarc_native_sync_submit_begin(sync, &desc, &id) != NULLARC_NATIVE_SYNC_OK ||
        id.queue_id != 7u || id.seq != 1u) return 11;
    if (nullarc_native_sync_submit_commit(sync, id, 42u) != NULLARC_NATIVE_SYNC_OK) return 12;
    if (nullarc_native_sync_event_success(sync, id, 42u) != NULLARC_NATIVE_SYNC_OK) return 13;

    nullarc_native_submission_info si;
    if (nullarc_native_sync_submission_query(sync, id, &si) != NULLARC_NATIVE_SYNC_OK ||
        si.state != NULLARC_NATIVE_SUBMISSION_SUCCESS) return 14;
    if (ctx.retired != 1 || ctx.handle != res ||
        ctx.state != NULLARC_NATIVE_SUBMISSION_SUCCESS ||
        ctx.reason != NULLARC_NATIVE_REASON_NONE) return 15;
    if (nullarc_native_sync_abi_version() != NULLARC_NATIVE_SYNC_ABI_VERSION) return 16;
    if (strcmp(nullarc_native_g2_status_name(NULLARC_NATIVE_G2_UNSUBMITTED), "unsubmitted") != 0)
        return 17;

    nullarc_native_g2_adapter_config acfg;
    nullarc_native_g2_adapter_config_init(&acfg);
    if (acfg.abi_version != NULLARC_NATIVE_G2_ADAPTER_ABI_VERSION) return 18;

    if (nullarc_native_sync_destroy(sync) != 0) return 19;
    printf("Item334 native sync link consumer: OK\n");
    return 0;
}
