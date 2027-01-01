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
EVENTS = ROOT / "src/nmplugin/NVMTLEventSync.m"
OBJECTS = ROOT / "src/nmplugin/NVMTLObjects.m"
TRANSPORT = ROOT / "src/vcn/phx_vcn_userclient_transport.cpp"
TRANSPORT_H = ROOT / "src/vcn/phx_vcn_userclient_transport.h"
DECODER = ROOT / "src/nmplugin/phxvcnvt_decoder.mm"


class AppProfileWiringTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lib = LIB.read_text()
        cls.vk = VK.read_text()
        cls.profile = PROFILE.read_text()
        cls.rec = REC.read_text()
        cls.ver = VER.read_text()
        cls.events = EVENTS.read_text()
        cls.objects = OBJECTS.read_text()
        cls.transport = TRANSPORT.read_text()
        cls.transport_h = TRANSPORT_H.read_text()
        cls.decoder = DECODER.read_text()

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
        # reflection keys), AIR text, and the SPIR-V prewarm store key must all
        # incorporate nvmtl_app_profile_cache_tag().
        self.assertIn("nvmtl_profile_spv_leaf(", self.lib)
        self.assertIn("nvmtl_profile_air_leaf(", self.lib)
        self.assertIn("nvmtl_app_profile_cache_tag()", self.lib)

        # 1) The SPIR-V digest key carries the profile for both memo and disk use.
        spv_key_fn = self.lib.split("static NSString *nvmtl_spvcache_key_digest(", 1)[1].split("\n}\n", 1)[0]
        self.assertRegex(spv_key_fn,
                         r"nvmtl_profile_spv_leaf\([^)]*,\s*nvmtl_app_profile_cache_tag\(\)\)",
                         "SPIR-V cache key builder must pass nvmtl_app_profile_cache_tag()")
        spv_path_fn = self.lib.split("static NSString *nvmtl_spvcache_path_digest(", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("return nvmtl_spvcache_path_for_key(nvmtl_spvcache_key_digest(h, stage));", spv_path_fn,
                      "SPIR-V disk cache path must use the same profiled digest key")

        # 2) AIR text cache path
        air_fn = self.lib.split("static NSString *nvmtl_aircache_path(", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("nvmtl_profile_air_leaf(", air_fn)
        self.assertIn("nvmtl_app_profile_cache_tag()", air_fn,
                      "AIR cache path builder must pass nvmtl_app_profile_cache_tag()")

        # 3) Persistent SPIR-V prewarm key builder (Item 128)
        prewarm_fn = self.lib.split("static BOOL nvmtl_spv_prewarm_make_key(", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("nvmtl_spv_prewarm_build_library_key(", prewarm_fn)
        self.assertIn("nvmtl_app_profile_cache_tag()", prewarm_fn,
                      "SPIR-V prewarm key builder must pass nvmtl_app_profile_cache_tag()")

        # Total call sites in NVMTLLibraryLoad.m must cover at least these three key sites.
        self.assertGreaterEqual(self.lib.count("nvmtl_app_profile_cache_tag()"), 3,
                                "expected the profile tag at SPIR-V, AIR, and prewarm key sites")

        # The stale sweep keeps the current translator and current schema only.
        self.assertIn("nvmtl_profile_spv_keep(de->d_name, gXlateTag)", self.lib)

    def test_mesa_namespace_is_profile_aware(self):
        self.assertIn("nvmtl_app_profile_cache_tag()", self.vk)
        self.assertIn("MESA_SHADER_CACHE_VERSION", self.vk)
        self.assertIn('(profile && *profile) ? "-"', self.vk)


    def test_runtime_options_are_separate_from_shader_cache_tags(self):
        self.assertIn("typedef struct nvmtl_runtime_options {", self.profile)
        self.assertIn("int surface_commit_wait;", self.profile)
        self.assertIn("int schedule_after_surface_writes;", self.profile)
        self.assertIn("int ws_wait_internal;", self.profile)
        self.assertIn("int surface_commit_wait_ms;", self.profile)
        self.assertIn("int runtime_only;", self.profile)
        self.assertIn("if (!p || !p->matched || p->runtime_only) return;", self.profile)
        # Runtime fields must not leak into the compile-option struct or the tag.
        compile_struct = self.profile.split("typedef struct nvmtl_compile_options {", 1)[1].split("}", 1)[0]
        for field in ("surface_commit_wait", "schedule_after_surface_writes", "ws_wait_internal"):
            self.assertNotIn(field, compile_struct)
        tag_fn = self.profile.split("static inline void nvmtl_profile_tag(", 1)[1]
        tag_canon = tag_fn.split('snprintf(canon', 1)[1].split("\n", 1)[0] if 'snprintf(canon' in tag_fn else tag_fn[:900]
        for field in ("surface_commit_wait", "schedule_after_surface_writes", "ws_wait_internal"):
            self.assertNotIn(field, tag_canon)

    def test_driver_wires_runtime_sync_options_without_hot_path_io(self):
        self.assertIn("static const nvmtl_app_profile *nvmtl_app_profile_this_process(void)", self.lib)
        self.assertIn('#import "nvmtl_app_profile.h"', self.events)
        # Each sync consumer resolves once per process and never reads a file itself.
        self.assertIn("nvmtl_surface_commit_wait_effective(profileOn", self.events)
        self.assertIn("nvmtl_runtime_wait_ms_resolve(profileMs", self.events)
        # Wave 8B RC1: schedule_after_surface_writes is resolved by the pure helper (WindowServer defers only when
        # kernel completion marks are unavailable); the profile resolution itself still happens in NVMTLEventSync.
        self.assertIn("nvmtl_ws_schedule_after_writes_resolve(profileAfter", self.events)
        self.assertIn("nvmtl_ws_schedule_after_writes_resolve", self.profile)
        self.assertIn("const nvmtl_app_profile *profile = nvmtl_app_profile_this_process();", self.events)
        self.assertIn("nvmtl_runtime_flag_resolve(profileInternal", self.objects)
        self.assertIn("const nvmtl_app_profile *profile = nvmtl_app_profile_this_process();", self.objects)
        self.assertNotIn("nvmtl_app_profile_read", self.events.split("@implementation NVMTLCommandBuffer", 1)[0])

    def test_vcn_gate_is_unified_across_registration_and_transport(self):
        self.assertIn("nvmtl_vcnvt_enabled(getenv(\"NVMTL_VCNVT\")", self.transport)
        for spelling in ("NVMTL_VCNVT", "NVMTL_VCN_VT", "NMXVT", "PHXVCNVT_REAL"):
            self.assertIn(spelling, self.transport.split("bool realModeEnabled()", 1)[1].split("}", 1)[0])
            self.assertIn(spelling, self.transport_h)
        self.assertIn("nvmtl_video_decode_gate.h", self.transport)
        self.assertIn("NVMTL_VCNVT=1", self.decoder)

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
