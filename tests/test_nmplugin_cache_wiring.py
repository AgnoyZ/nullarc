#!/usr/bin/env python3
"""Static wiring checks for the NVMTL cache integrity contract.

The behavioural regressions live in test_nmplugin_cache_integrity.c; this file
only proves that the driver's cache call sites actually use the bounded,
checksummed, versioned path instead of the old unbounded reads.
"""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
LIB = ROOT / "src/nmplugin/NVMTLLibraryLoad.m"
VK = ROOT / "src/nmplugin/nvmtl_vk.c"
REC = ROOT / "src/nmplugin/nvmtl_cache_rec.h"
VER = ROOT / "src/nmplugin/nvmtl_cache_version.h"
PROFILE = ROOT / "src/nmplugin/nvmtl_app_profile.h"


class CacheWiringTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lib = LIB.read_text()
        cls.vk = VK.read_text()
        cls.rec = REC.read_text()
        cls.ver = VER.read_text()
        cls.profile = PROFILE.read_text()

    def test_record_header_has_bounds_and_checksum(self):
        self.assertIn('#define NVMTL_CACHE_HEADER_BYTES   48u', self.rec)
        self.assertIn("#define NVMTL_CACHE_FORMAT_VERSION 1u", self.rec)
        self.assertIn("CC_SHA256", self.rec)
        self.assertIn("NVMTL_CACHE_ERR_OVERSIZE", self.rec)
        self.assertIn("NVMTL_CACHE_ERR_LENGTH", self.rec)
        self.assertIn("claimed != (uint64_t)(buf_len - NVMTL_CACHE_HEADER_BYTES)", self.rec)
        self.assertIn("nvmtl_cache_write_atomic", self.rec)
        self.assertIn("rename(tmp, path)", self.rec)

    def test_no_unbounded_cache_reads_remain(self):
        # The only file read left outside the bounded helper is air-opt's own
        # temporary output, which is read through nvmtl_cache_read_limited too.
        self.assertNotIn("dataWithContentsOfFile", self.lib)
        self.assertNotIn("stringWithContentsOfFile", self.lib)
        self.assertNotIn("[NSData dataWithContentsOfFile", self.lib)

    def test_store_is_atomic(self):
        self.assertIn("nvmtl_cache_write_atomic(path.fileSystemRepresentation", self.lib)
        self.assertIn("nvmtl_cache_store_record", self.lib)

    def test_each_cache_uses_its_kind_on_both_paths(self):
        for kind in ("SPIRV", "FN_CONST", "AIR_TEXT", "INDEX", "REFLECT", "LINK", "VARIANT"):
            self.assertGreaterEqual(
                self.lib.count(f"NVMTL_CACHE_KIND_{kind}"), 2,
                f"expected {kind} on both read and write paths")

    def test_air_text_name_carries_the_contract_version(self):
        # The leaf literal moved into the app-profile helper (which also builds
        # the profile-aware name); the driver still passes the contract version.
        self.assertIn(".cll", self.lib + self.profile)
        self.assertIn("NVMTL_CACHE_CONTRACT_VERSION", self.lib)
        self.assertIn("nvmtl_profile_air_leaf(", self.lib)
        # The old untagged .ll name must no longer be produced.
        self.assertNotIn('@"u2.ll" : @"ll"', self.lib)

    def test_index_record_is_versioned(self):
        self.assertIn('@"v": @2', self.lib)
        self.assertIn('@"tag": @NVMTL_CACHE_CONTRACT_VERSION', self.lib)
        self.assertIn('[rec[@"tag"] isEqual:@NVMTL_CACHE_CONTRACT_VERSION]', self.lib)

    def test_spirv_legacy_validation_is_structural(self):
        self.assertIn("nvmtl_spirv_is_whole", self.lib)
        self.assertIn("nvmtl_air_text_is_whole", self.lib)

    def test_mesa_cache_is_namespaced_by_build(self):
        self.assertIn('NVMTL_CACHE_CONTRACT_VERSION', self.ver)
        self.assertIn('#include "nvmtl_cache_version.h"', self.vk)
        self.assertIn("MESA_SHADER_CACHE_VERSION", self.vk)
        self.assertIn("nvmtl_set_mesa_cache_version", self.vk)


if __name__ == "__main__":
    unittest.main()
