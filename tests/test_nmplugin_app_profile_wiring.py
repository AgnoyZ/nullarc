#!/usr/bin/env python3
"""Static wiring checks for NVMTL per-app compile profiles.

The behavioural regressions live in test_nmplugin_app_profile.c; this file
proves the driver actually uses the helper at every shader-cache key site and
that the Item #32 record/version contract is untouched for unprofiled apps.
"""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
LIB = ROOT / "src/nmplugin/NVMTLLibraryLoad.m"
VK = ROOT / "src/nmplugin/nvmtl_vk.c"
PROFILE = ROOT / "src/nmplugin/nvmtl_app_profile.h"
REC = ROOT / "src/nmplugin/nvmtl_cache_rec.h"
VER = ROOT / "src/nmplugin/nvmtl_cache_version.h"


class AppProfileWiringTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lib = LIB.read_text()
        cls.vk = VK.read_text()
        cls.profile = PROFILE.read_text()
        cls.rec = REC.read_text()
        cls.ver = VER.read_text()

    def test_profile_header_has_one_evidenced_option(self):
        self.assertIn('#define NVMTL_APP_PROFILE_SCHEMA "p1"', self.profile)
        self.assertIn("NVMTL_APP_PROFILE_TAG_PREFIX", self.profile)
        # The only compile-affecting option is the AIR unroll switch; adding a
        # speculative knob here is exactly what this item forbids.
        self.assertIn("int unroll;", self.profile)
        self.assertNotIn("int bindless", self.profile)
        self.assertNotIn("int skip_fs", self.profile)

    def test_driver_reads_a_bounded_root_owned_profile_file(self):
        self.assertIn('#include "nvmtl_app_profile.h"', self.lib)
        self.assertIn("/Library/GPUBundles/nvmtl/app-profiles.conf", self.lib)
        self.assertIn("NVMTL_APP_PROFILE_MAX_BYTES", self.lib)
        self.assertIn("O_NOFOLLOW", self.lib)
        self.assertIn("S_IWGRP | S_IWOTH", self.lib)
        self.assertIn("NVMTL_APP_PROFILES", self.lib)
        # Environment / global conf wins: a profile only fills an unset switch.
        self.assertIn('getenv("NVMTL_NO_AIR_UNROLL")', self.lib)

    def test_profile_applies_before_the_translator_tag(self):
        body = self.lib.split("static int nvmtl_xlate_ready(void)", 1)[1]
        once = body.split("dispatch_once(&once, ^{", 1)[1]
        self.assertLess(once.index("nvmtl_app_profile_for_this_process"),
                        once.index("nvmtl_translator_cache_tag"),
                        "profile must set unroll before the translator cache tag is built")

    def test_every_shader_cache_key_carries_the_profile(self):
        # SPIR-V (and, through the same helper, function-constant, linked and
        # reflection keys) plus AIR text.
        self.assertIn("nvmtl_profile_spv_leaf(", self.lib)
        self.assertIn("nvmtl_profile_air_leaf(", self.lib)
        self.assertIn("nvmtl_app_profile_cache_tag()", self.lib)
        # Both builder call sites must pass the tag: the central SPIR-V builder
        # (which also serves function-constant, variant, reflection and link
        # entries) and the AIR text builder.  The Mesa site is in nvmtl_vk.c.
        self.assertEqual(self.lib.count("nvmtl_app_profile_cache_tag()"), 2,
                         "expected the tag at the SPIR-V and AIR key sites")
        # The stale sweep keeps the current translator and current schema only.
        self.assertIn("nvmtl_profile_spv_keep(de->d_name, gXlateTag)", self.lib)

    def test_mesa_namespace_is_profile_aware(self):
        self.assertIn("nvmtl_app_profile_cache_tag()", self.vk)
        self.assertIn("MESA_SHADER_CACHE_VERSION", self.vk)
        self.assertIn('(profile && *profile) ? "-"', self.vk)

    def test_item32_contract_is_preserved(self):
        # Default profile must keep Item #32 file names and record format.
        self.assertIn("#define NVMTL_CACHE_FORMAT_VERSION 1u", self.rec)
        self.assertIn("#define NVMTL_CACHE_CONTRACT_VERSION", self.ver)
        self.assertIn('"%s.%s.%s.c3.spv"', self.profile)
        self.assertIn('"%s.%s.%s.cll"', self.profile)
        # No profile may leak into the index/memo caches, which do not compile.
        idx = self.lib.split("static NSString *nvmtl_idx_path", 1)[1].split("static _Atomic", 1)[0]
        self.assertNotIn("profile", idx)


if __name__ == "__main__":
    unittest.main()
