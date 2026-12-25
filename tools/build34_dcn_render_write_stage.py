"""Derive the offline build34 plugin attachment observation stage."""

import hashlib


INPUTS = {
    # Re-pinned after the Metal RT / sync-profile / VCN plugins landed on main; the DCN attachment
    # anchors below are unchanged (the VCNVT selector block strip was deliberately re-anchored).
    # Item #74's one-line DeviceRemoved fault classification in nvmtlFinishExecution left every
    # anchor below untouched, so only that file's digest moved (PR #32 follow-up).
    # Stage 0 native-compute-backend routing (docs/NATIVE-COMPUTE-BACKEND.md): one #include in
    # NVMTLDevice.m and one decision block in nvmtl_vk_cmd_dispatch. Every DCN anchor below is
    # untouched and still matches exactly once; only these two digests moved.
    # Stage 2 Phase 1 (native compute batch engine): three #includes in NVMTLDevice.m and the
    # opt-in readiness probe + counter accessor in nvmtl_vk.c. Every DCN anchor below is still
    # present exactly once and was re-verified; only these two digests moved again.
    # Stage 2B (VMID-safe runtime submission): two #includes in NVMTLDevice.m, the ABI classifier
    # call at compute-pipeline creation and the per-command-buffer recording in
    # nvmtl_vk_cmd_dispatch in nvmtl_vk.c, and four native-ABI fields on nvk_pipeline in
    # nvmtl_vk.h. Every DCN anchor below is still present exactly once and was re-verified; only
    # NVMTLDevice.m, nvmtl_vk.c and nvmtl_vk.h moved.
    # Stage 2D (async multi-CB runtime + pure-C transport + opt-in driver commit): includes and the
    # native-commit hooks in NVMTLDevice.m / NVMTLObjects.m / NVMTLEventSync.m and the runtime wiring plus the
    # Stage 2D pipeline fields in nvmtl_vk.c / nvmtl_vk.h. Every DCN anchor below is still present exactly once
    # and was re-verified; only these five digests moved.
    # Stage 2D Phase 2A r2 (un-lowered Set-0 ABI classification + per-threadgroup Wave32 native ISA cache): the
    # opt-in classification and native commit in nvmtl_vk.c and the per-variant fields in nvmtl_vk.h. Every DCN
    # anchor below is still present exactly once and was re-verified; only nvmtl_vk.c and nvmtl_vk.h moved.
    # P0 zero-copy (persistent VMID B Shared MTLBuffers + RADV/native coherence boundaries): nvmtl_vk.c,
    # NVMTLObjects.m, NVMTLDevice.m and NVMTLEventSync.m changed; every DCN anchor below is still present
    # exactly once and was re-verified; only these four digests moved.
    # Item 265: honest device-lost/resilience latch + first-failure attribution in nvmtl_vk.c / nvmtl_vk.h /
    # NVMTLObjects.m, and surface-upgrade generation publish + churn telemetry in NVMTLDevice.m. Every DCN anchor
    # below is still present exactly once; only these four digests moved.
    # Item 282: fail-closed NULL synthetic error CB guard across the nvmtl_vk.c/nvmtl_vk.h recording API and the
    # early render-encoder refusal in NVMTLObjects.m; every DCN anchor below is untouched and still matches
    # exactly once; only these three digests moved.
    "NVMTLDevice.m": "23cb8bf9977c2f3bdf45f28d239c958b839a7fd1f1b448abb59ba07ce7b0891d",
    # Wave 17B (Item 269): render-first event-only blit record drop in NVMTLObjects.m and the read-only
    # native_buf_host callback wiring for G2 vertex-format conversion staging in nvmtl_vk.c; every DCN anchor
    # below is untouched and still matches exactly once, only these two digests moved.
    "NVMTLObjects.m": "be0c205b43998f9d889c46e3c9e6356722d4ca0225a942c39dc86227224b0f57",
    # NVMTLEventSync.m moved with the Wave 14d host-backed present gate after the previous pin; re-pinned so
    # the offline DCN attachment suite tracks main (Item 265 touches none of its anchors).
    "NVMTLEventSync.m": "7688a64d8774a22ab18c2860d765bab4e95363121a2ec64b36540f9a99b1149e",
    "nvmtl_vk.c": "ea504cd4418d6e4ad51e5f928f108e42affdfb305f4fbed848dfc6ed7ed69687",
    "nvmtl_vk.h": "d9de41af605d6bbfe6c1d219dc81f564fd6e9a5a2b6e7c3955012095af4b33dd",
}


def stage(inputs):
    sources = {}
    for name, digest in INPUTS.items():
        data = inputs.get(name, b"")
        if hashlib.sha256(data).hexdigest() != digest:
            raise ValueError(f"Build34 DCN attachment source drift: {name}")
        sources[name] = data.decode()

    def replace(name, old, new):
        if sources[name].count(old) != 1:
            raise ValueError(f"Build34 DCN attachment anchor drift: {name}: {old[:75]}")
        sources[name] = sources[name].replace(old, new)

    header = "nvmtl_vk.h"
    replace(header, '#include "nvmtl_sample_positions.h"\n',
            '#include "nvmtl_sample_positions.h"\n#include "build34_dcn_render_write.h"\n')
    replace(header, "nvmtl_ss_grant sharedGrant; /* selector-23 grant this buffer actually wrapped (zero = none): retire it, never assume it */ } nvk_buffer;",
            "nvmtl_ss_grant sharedGrant; /* selector-23 grant this buffer actually wrapped (zero = none): retire it, never assume it */ unsigned dcn_host_allocation; } nvk_buffer;")
    replace(header, "uint64_t up_token; } nvk_image;",
            "uint64_t up_token; nvmtl_dcn_attachment dcn_attachment; } nvk_image;")
    replace(header, "               } nvk_cmdbuf;",
            "                 nvmtl_dcn_recording dcn_recording;\n"
            "                 nvmtl_dcn_observation dcn_completed;\n"
            "               } nvk_cmdbuf;")
    replace(header, "col_layer[NVMTL_NCOL];  } nvk_pass;",
            "col_layer[NVMTL_NCOL]; uint32_t dcn_clear_store; } nvk_pass;")

    replace("NVMTLDevice.m",
            "                    t->_hostBuf = hb; t->_hostOn = YES;",
            """                    nvmtl_dcn_set_surface(&t->_i.dcn_attachment, surf, plane, IOSurfaceGetPlaneCount(surf),
                        IOSurfaceGetPixelFormat(surf), IOSurfaceGetWidth(surf), sh, row, alloc);
                    t->_hostBuf = hb; t->_hostOn = YES;""")
    replace("NVMTLObjects.m", "        MTLStoreAction sa = ca.storeAction;\n",
            """        MTLStoreAction sa = ca.storeAction;
        if (ca.loadAction == MTLLoadActionClear && sa == MTLStoreActionStore && !rx &&
            !ca.level && !ca.slice && !ca.depthPlane && NL == 1)
            _pass.dcn_clear_store |= 1u << i;
""")

    vk = "nvmtl_vk.c"
    replace(vk, "    out->map = ptr; out->alloc = size; out->imported = 1; out->htype = mt + 1;\n",
            "    out->map = ptr; out->alloc = size; out->imported = 1; out->htype = mt + 1;\n"
            "    out->dcn_host_allocation = mr.size && mr.size <= size;\n")
    replace(vk, "typedef struct { size_t off, len; } pool_range;",
            '#include "build34_dcn_external_alias.h"\n\n'
            "typedef struct { size_t off, len; } pool_range;")
    replace(vk, '    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(buffer texture)");\n',
            """    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(buffer texture)");
    if (b->imported && b->map && !b->placed && b->alloc == b->size && !at &&
        !a8 && bpp == 4 && vkfmt == VK_FORMAT_B8G8R8A8_UNORM &&
        (out->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        PFN_vkGetImageSubresourceLayout get_layout = (PFN_vkGetImageSubresourceLayout)
            pvkGetInstanceProcAddr(g_inst, "vkGetImageSubresourceLayout");
        VkImageSubresource subresource = {
            g_linmod ? VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 };
        VkSubresourceLayout actual = {0};
        if (get_layout) {
            get_layout(g_dev, (VkImage)out->img, &subresource, &actual);
            nvmtl_dcn_set_alias(&out->dcn_attachment, out->img, out->view, b->buf, out->mem,
                w, h, row_pitch, b->size, mr.size, actual.rowPitch, actual.offset, actual.size);
        }
    }
""")
    replace(vk, "    c->in_rp = 1;\n    for (uint32_t i = 0; i < NVMTL_NCOL; i++) c->fetchview[i]",
            """    c->in_rp = 1;
    for (uint32_t slot = 0; slot < ncol; ++slot) {
        if (!cf[slot]) continue;
        const nvk_image *image = ps->col[slot];
        if (!(ps->dcn_clear_store & (1u << slot)) || (ps->load & NVMTL_LOAD_COLOUR(slot)) ||
            cf[slot] != VK_FORMAT_B8G8R8A8_UNORM || image->fmt != cf[slot] ||
            !(image->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || p->samples > 1 || image->samples > 1 ||
            ps->layers > 1 || image->mips != 1 || image->layers != 1 || image->mtl_type != 2 ||
            ps->col_level[slot] || ps->col_layer[slot] || ps->res[slot] ||
            ps->colw[slot] != ps->w || ps->colh[slot] != ps->h)
            continue;
        nvmtl_dcn_record_attachment(&c->dcn_recording, &image->dcn_attachment, image->img,
            ps->colview[slot], image->mem, ps->w, ps->h);
    }
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) c->fetchview[i]""")
    replace(vk, "    pvkCmdEndRenderPass(c->cb); c->in_rp = 0;\n",
            "    pvkCmdEndRenderPass(c->cb); c->in_rp = 0;\n"
            "    nvmtl_dcn_end_pass(&c->dcn_recording);\n")
    replace(vk, "static void nvmtl_cmd_retire(nvk_cmdbuf *c)\n{\n",
            "static void nvmtl_cmd_retire(nvk_cmdbuf *c)\n{\n"
            "    c->dcn_recording = (nvmtl_dcn_recording){0};\n"
            "    c->dcn_completed = (nvmtl_dcn_observation){0};\n")
    replace(vk, "struct nvmtl_inflight { nvk_cmdbuf *c; VkFence fence; nvmtl_prologue pre; uint64_t pt[8]; nvmtl_ss_receipt ssReceipt; };",
            """struct nvmtl_inflight { nvk_cmdbuf *c; VkFence fence; nvmtl_prologue pre; uint64_t pt[8];
    nvmtl_ss_receipt ssReceipt;   /* selector-23 submit receipt: still referenced by nvmtl_ss_inflight_receipt */
    nvmtl_dcn_observation dcn_submitted;
};
static uint64_t nvmtl_dcn_submit_serial;""")
    replace(vk, "    memset(f, 0, sizeof *f); f->c = c;\n",
            "    memset(f, 0, sizeof *f); f->c = c;\n"
            "    if (c) c->dcn_completed = (nvmtl_dcn_observation){0};\n")
    # The DCN harness compiles only the actual QueueSubmit/DCN observation window; the selector-23 target
    # declaration/receipt lives outside that window and is stripped with it so the staging stays CPU-only.
    replace(vk, """    // The target enters with THIS submit call. It is declared only now, after every preparation step has succeeded,\n    // immediately before the final QueueSubmit and under the same mutex that captures the one-shot receipt. Every\n    // exit below revokes it, so a zero kernel submit, preparation failure or QueueSubmit error cannot leak a target\n    // into the next ordinary submit on this thread/connection.\n    const uint64_t connection = nvmtl_ss_connection();\n    const int targeted = connection && nvmtl_ss_declare_target && nvmtl_ss_clear_target && nvmtl_ss_submit_receipt &&\n                         targetSurfaceID && targetGeneration && targetPlane == 0;\n    if (targeted) nvmtl_ss_declare_target(connection, targetSurfaceID, targetPlane, targetGeneration);\n    result = g_state == 1 ? pvkQueueSubmit(g_queue, 1, &si, fence) : VK_ERROR_DEVICE_LOST;\n    if (targeted) {\n        if (result == VK_SUCCESS) {\n            nvmtl_ss_submit_receipt(connection, &f->ssReceipt.surfaceID, &f->ssReceipt.plane,\n                                    &f->ssReceipt.generation, &f->ssReceipt.seq);\n            f->ssReceipt.connection = connection;\n            f->ssReceipt.epoch = nvmtl_ss_epoch();\n        }\n        nvmtl_ss_clear_target(connection);\n        if (result != VK_SUCCESS || !f->ssReceipt.seq || f->ssReceipt.surfaceID != targetSurfaceID ||\n            f->ssReceipt.plane != targetPlane || f->ssReceipt.generation != targetGeneration)\n            f->ssReceipt = (nvmtl_ss_receipt){0};\n    }\n    pthread_mutex_unlock(&nvmtl_submit_mutex);\n""",
            "    result = g_state == 1 ? pvkQueueSubmit(g_queue, 1, &si, fence) : VK_ERROR_DEVICE_LOST;\n"
            "    pthread_mutex_unlock(&nvmtl_submit_mutex);\n")
    replace(vk, "    result = g_state == 1 ? pvkQueueSubmit(g_queue, 1, &si, fence) : VK_ERROR_DEVICE_LOST;\n",
            """    result = g_state == 1 ? pvkQueueSubmit(g_queue, 1, &si, fence) : VK_ERROR_DEVICE_LOST;
    if (result == VK_SUCCESS && !c->in_rp && !c->encoding_error && !c->skipped)
        f->dcn_submitted = nvmtl_dcn_submit(&c->dcn_recording, &nvmtl_dcn_submit_serial);
""")
    replace(vk, "    nvmtl_perf_submit(perf_sets, pt);\n    return 0;\n",
            "    nvmtl_perf_submit(perf_sets, pt);\n"
            "    c->dcn_completed = f->dcn_submitted;\n"
            "    f->dcn_submitted = (nvmtl_dcn_observation){0};\n    return 0;\n")

    events = "NVMTLEventSync.m"
    replace(events, "    BOOL copyInputsPrepared, hasHostCopies;\n",
            "    BOOL copyInputsPrepared, hasHostCopies;\n"
            "    nvmtl_dcn_observation landedAttachment;\n")
    replace(events, "static _Atomic unsigned gsub_inflight;",
            """static void nvmtl_dcn_part_landed(NVMTLSubmissionPart *part, BOOL published) {
    const nvmtl_dcn_observation observed = part->commands.dcn_completed;
    part->commands.dcn_completed = (nvmtl_dcn_observation){0};
    part->landedAttachment = (nvmtl_dcn_observation){0};
    if (!published || !observed.serial) return;
    for (NVMTLTexture *texture in part->surfaces) {
        if (texture->_parent || !texture->_surfOwned || !texture->_hostOn || texture->_hostCopy ||
            texture->_vramOn || texture->_plane || texture->_surf != observed.attachment.surface)
            continue;
        if (!nvmtl_dcn_same_attachment(&observed.attachment, &texture->_i.dcn_attachment) ||
            texture->_i.img != observed.attachment.image || texture->_i.view != observed.attachment.view ||
            texture->_i.mem != observed.attachment.memory || texture->_hostBuf.mem != observed.attachment.memory ||
            texture->_hostBuf.buf != observed.attachment.buffer || !texture->_hostBuf.imported ||
            texture->_hostBuf.moff || texture->_hostBuf.size != observed.attachment.import_bytes ||
            texture->_hostBuf.map != IOSurfaceGetBaseAddress(texture->_surf))
            continue;
        if (part->landedAttachment.serial) { part->landedAttachment = (nvmtl_dcn_observation){0}; return; }
        part->landedAttachment = observed;
    }
}
static _Atomic unsigned gsub_inflight;""")
    replace(events, "        nvmtl_ws_submit_evidence(part, evidence);\n        if (!published) {\n",
            "        nvmtl_ws_submit_evidence(part, evidence);\n"
            "        nvmtl_dcn_part_landed(part, published);\n"
            "        if (!published) {\n")
    return sources
