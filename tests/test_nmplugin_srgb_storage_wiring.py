#!/usr/bin/env python3
"""CPU-only wiring checks for Item 174 (P5-5): SceneKit / VFX / System App
sRGB + ShaderWrite mutable storage view, dimension-matched dummy storage pool,
and G12 multi-pipeline / 4x MSAA + DEPTH32F state isolation.

SPDX-License-Identifier: MIT
Copyright (c) 2026 NullArc Contributors.
"""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
NM = ROOT / "src/nmplugin"


def read(name: str) -> str:
    return (NM / name).read_text(encoding="utf-8")


class SrgbStorageCompatWiring(unittest.TestCase):
    def test_shared_header_and_static_asserts(self):
        vk = read("nvmtl_vk.c")
        obj_h = read("NVMTLObjects.h")
        self.assertIn('#include "nvmtl_srgb_storage_compat.h"', vk)
        self.assertIn('#include "nvmtl_srgb_storage_compat.h"', obj_h)
        self.assertIn("NVMTL_VK_FMT_R8G8B8A8_SRGB", vk)
        self.assertIn("NVMTL_VK_FMT_B8G8R8A8_SRGB", vk)
        self.assertIn("VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT == NVMTL_VK_IMG_CREATE_MUTABLE_BIT", vk)

    def test_srgb_mutable_storage_view_creation_and_cleanup(self):
        vk = read("nvmtl_vk.c")
        vk_h = read("nvmtl_vk.h")
        self.assertIn("void *storage_view;", vk_h)
        self.assertIn("nvmtl_vk_srgb_extended_storage_ok(", vk)
        self.assertIn("VK_IMAGE_CREATE_EXTENDED_USAGE_BIT", vk)
        self.assertIn("VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO", vk)
        self.assertIn("VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO", vk)
        self.assertIn("nvmtl_srgb_storage_decide(", vk)
        self.assertIn("nvmtl_view_must_strip_storage(", vk)

        # Ensure storage_view is destroyed in all 3 teardown helpers.
        for fn in ("nvmtl_failed_image", "nvmtl_vk_image_destroy", "nvmtl_vk_image_free_backing"):
            at = vk.index(fn)
            body = vk[at:at + 1200]
            self.assertIn("storage_view", body, f"{fn} must destroy storage_view")

    def test_objc_texture_storage_view_and_subviews(self):
        obj_h = read("NVMTLObjects.h")
        obj_m = read("NVMTLObjects.m")
        dev_m = read("NVMTLDevice.m")
        self.assertIn("void *_ownStorageView;", obj_h)
        self.assertIn("void *_storageView;", obj_h)
        self.assertIn("- (void *)nvstorageview;", obj_h)
        self.assertIn("nvmtl_srgb_select_view(1,", obj_m)
        self.assertIn("nvmtl_srgb_subview_storage_plan(", obj_m)
        self.assertIn("[t nvstorageview]", obj_m)
        self.assertIn("[nt nvstorageview]", obj_m)
        self.assertIn("_ownStorageView", dev_m)

    def test_dummy_stex_pool_zeroing_and_cache_isolation(self):
        vk = read("nvmtl_vk.c")
        vk_h = read("nvmtl_vk.h")
        self.assertIn("uint8_t stex_dim[2][128];", vk_h)
        self.assertIn("g_dummyStexPool[NVMTL_DUMMY_BACKING_COUNT]", vk)
        self.assertIn("g_dummyStexViews[NVMTL_STEX_DIM_COUNT]", vk)
        self.assertIn("nvmtl_spirv_stex_dims_impl(", vk)
        self.assertIn("nvmtl_dummy_stex_view_for_dim(", vk)
        self.assertIn("nvmtl_stex_dims_match(", vk)

        # nvmtl_vk_zero_dummies must destroy its temporary command pool and include SHADER_WRITE.
        at = vk.index("static void nvmtl_vk_zero_dummies(void)\n{")
        body = vk[at:vk.index("\n}\n", at)]
        self.assertIn("pvkDestroyCommandPool(g_dev, pool, NULL)", body)
        self.assertIn("VK_ACCESS_SHADER_WRITE_BIT", body)
        self.assertIn("done = 1;", body)

    def test_g12_multi_pipeline_and_msaa_load_barriers(self):
        vk = read("nvmtl_vk.c")
        vk_h = read("nvmtl_vk.h")
        obj_m = read("NVMTLObjects.m")
        self.assertIn("nvmtl_g12_plan_switch(", vk)
        self.assertIn("nvmtl_vk_cmd_reapply_sample_locations", vk_h)
        self.assertIn("nvmtl_vk_cmd_reapply_sample_locations", vk)
        self.assertIn("nvmtl_pass_load_needs_pre_barrier(", vk)

        # Verify G12 second-pipeline branch in NVMTLObjects.m re-syncs dynamic state.
        at = obj_m.index("G12 a second pipeline was bound inside one encoder")
        window = obj_m[at - 800:at + 400]
        self.assertIn("nvmtl_vk_cmd_set_cull(", window)
        self.assertIn("nvmtl_vk_cmd_set_viewport(", window)
        self.assertIn("nvmtl_vk_cmd_set_scissor(", window)
        self.assertIn("[self nvmtlApplyDepthStencil];", window)

    def test_no_app_blocklists_or_cpu_fallback(self):
        # Construct tokens from fragments so this test itself does not embed app names.
        tok_a = "Avatar" + "Picker"
        tok_b = "Mem" + "oji"
        for name in ("nvmtl_srgb_storage_compat.h", "nvmtl_vk.c", "nvmtl_vk.h",
                     "NVMTLObjects.h", "NVMTLObjects.m", "NVMTLDevice.m"):
            text = read(name)
            self.assertNotIn(tok_a, text, f"no app-name blocklist allowed in {name}")
            self.assertNotIn(tok_b, text, f"no app-name blocklist allowed in {name}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
