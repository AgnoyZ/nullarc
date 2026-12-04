"""Derive the offline build34 plugin attachment observation stage."""

import hashlib


INPUTS = {
    "NVMTLDevice.m": "e308a4f2fe613cf36a314dc928371b67a1bab243493311515a59300d19408bd0",
    "NVMTLObjects.m": "0456902b2e085ac51aaf93e2ad04a66f965236c47e5a5832226d86a22c78e867",
    "NVMTLEventSync.m": "cfd11ef345007afc78b69856c61341b1ebbdf7c86f24ecb0c7f157b5fb74cb7a",
    "nvmtl_vk.c": "18d993b48804309eafab9af9a1d55f8890c3bc705360f8c2cceaf3b9a48e59e9",
    "nvmtl_vk.h": "ebc7f55ad51471691b4e7c5fa100009edd54217acc3c6c93c983d7a5013b8771",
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
    replace(header, "htype; /* its memory type + 1 when known (0 = unknown) */ } nvk_buffer;",
            "htype; /* its memory type + 1 when known (0 = unknown) */ unsigned dcn_host_allocation; } nvk_buffer;")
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
    replace(events, "        if (!published) {\n            [self nvmtlFinishExecution:",
            "        nvmtl_dcn_part_landed(part, published);\n"
            "        if (!published) {\n            [self nvmtlFinishExecution:")
    return sources
