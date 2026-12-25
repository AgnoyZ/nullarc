#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 18B W18B-NM1 (Item 272) offline contract tests.

Track A: multipass G0 clear-prefix closure, per-draw PS Set-0 table VA, and MP refusal
log. This file verifies the shared interface contracts and the fail-closed behaviors in
the Track A source files (ASan/UBSan C suites run separately by `make`):

  1. G0 clear-prefix SPI_BARYC_CNTL = 0x00020000 (POS_FLOAT_LOCATION=SAMPLE GFX11 invariant).
  2. G2 multi-pass validator segmentation: G0 color-clear prefix segments are validated with
     nvmtl_pm4_gfx11_render_validate_ib(), only G2 pass segments count against expected_passes,
     clear-prefix count is bounded, and a stray/malformed/excess preamble fails closed.
  3. Depth-RT dependency tracking: multipass written_rts includes su.depth_va / su.stencil_va.
  4. Per-draw PS Set-0 descriptor table VA overrides (ps_desc_table_va / ps_desc_table_dirty)
     emitted at SPI_SHADER_USER_DATA_PS_0 + off, with 64B alignment / non-zero fail-closed
     checks in the classifier, emitter, and IB validator.
  5. NVMTL_RENDER_G2_LOG exact-"1" multipass refusal log (nvmtl-g2: mp-refuse ...) plus
     nvmtl_mp_last_fail_mask() TLS contract, cleared on entry/success.
  6. C/Python/doc/make wiring, kKextBuild == 36, and privacy (no host user paths).
"""

from __future__ import annotations

from pathlib import Path
import re
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


MP_H = "src/nmplugin/nvmtl_native_render_multipass.h"
MP_C = "src/nmplugin/nvmtl_native_render_multipass.c"
G2_H = "src/nmplugin/nvmtl_native_render_g2.h"
G2_C = "src/nmplugin/nvmtl_native_render_g2.c"
PM4_C = "src/nmplugin/nvmtl_pm4_gfx11_render.c"
MP_TEST = "tests/test_native_render_multipass.c"
G2_TEST = "tests/test_native_render_g2.c"
W15_TEST = "tests/test_wave15_nm1_g2_multipass_rtt.py"
DOC = "docs/wave18b-nm1-multipass-clear.md"


class Wave18bNm1MultipassClearTests(unittest.TestCase):
    def check_tokens(self, text: str, tokens, label: str) -> None:
        missing = [t for t in tokens if t not in text]
        self.assertEqual(missing, [], f"{label}: missing tokens {missing}")

    def test_g0_clear_prefix_baryc(self) -> None:
        c = read(PM4_C)
        self.check_tokens(c, (
            "SPI_BARYC_CNTL: POS_FLOAT_ULC=0, POS_FLOAT_LOCATION=SAMPLE (2) -> 0x00020000",
            "emit_ctx_reg(ib, NVMTL_R_0286E0_SPI_BARYC_CNTL, 0x00020000u)",
        ), 'pm4')
        # The legacy POS_FLOAT_LOCATION=0 (center) reset must be gone from the shared preamble.
        self.assertNotIn("SPI_BARYC_CNTL: POS_FLOAT_ULC=0, POS_FLOAT_LOCATION=0 (center) -> 0", c)
        self.assertNotIn("emit_ctx_reg(ib, NVMTL_R_0286E0_SPI_BARYC_CNTL, 0u)", c)

    def test_shared_interface_contracts(self) -> None:
        g2h = read(G2_H)
        self.check_tokens(g2h, (
            "#define NVMTL_G2_DRAW_HAS_PS_DESC_TABLE 1",
            "uint64_t                ps_desc_table_va;",
            "uint32_t                ps_desc_table_dirty;",
            "NVMTL_G2_MAX_CLEAR_PREFIXES_PER_PASS 4u",
            "uint32_t    clear_prefix_count;",
        ), 'g2_h')
        mph = read(MP_H)
        self.check_tokens(mph, (
            "#define NVMTL_MP_HAS_LAST_FAIL_MASK 1",
            "uint64_t nvmtl_mp_last_fail_mask(void);",
            "#define NVMTL_MP_HAS_NOTE_SKIP_REASON 1",
            "void nvmtl_mp_note_skip_reason(const char *reason);",
            "SPI_BARYC_CNTL in {0x00000000, 0x00020000}",
        ), 'mp_h')

    def test_g2_multipass_clear_prefix_segmentation(self) -> None:
        c = read(G2_C)
        self.check_tokens(c, (
            "g2_segment_has_spi_tmpring_size",
            "nvmtl_pm4_gfx11_render_validate_ib(ib + start, end - start, &g0info)",
            "nvmtl_g2_validate_ib_ex(ib + start, end - start, 0, 1, &sub)",
            "too many color-clear prefix segments before a G2 pass",
            "multi-pass IB ends with a color-clear prefix without a following G2 pass",
            "color-clear prefix segment must contain exactly one clear draw",
            "pass_ctx_idx",
            "clear_run",
            # Wave 18C (Item 273): shared GFX11 1x SPI_BARYC_CNTL whitelist {0x00000000, 0x00020000}.
            "SPI_BARYC_CNTL not in {0x00000000, 0x00020000} (GFX11 1x invariant)",
        ), 'g2_c')
        # Every G2 pass segment must be bounded by the pass+clear preamble limit.
        self.assertIn("G2_MP_MAX_SEGMENTS", c)
        # Old single-preamble count semantics is replaced by G2 pass count semantics.
        self.assertIn("multi-pass G2 pass preamble count != expected_passes", c)

    def test_depth_rt_dependency_tracking(self) -> None:
        c = read(MP_C)
        self.check_tokens(c, (
            "track depth/stencil RT writes in written_rts",
            "written_rts[n_written_rts].va = su.depth_va;",
            "written_rts[n_written_rts].bytes = su.depth_bytes;",
            "written_rts[n_written_rts].va = su.stencil_va;",
        ), 'mp_c')

    def test_per_draw_ps_set0_table(self) -> None:
        c = read(G2_C)
        self.check_tokens(c, (
            "uint64_t cur_ps_desc_table_va = pass->set0_table_va;",
            "const uint64_t want_ps_desc_table_va = (d->ps_desc_table_va != 0ull)",
            "const int ps_desc_table_dirty = (d->ps_desc_table_dirty != 0u)",
            "!g2_is_valid_va(want_ps_desc_table_va, 64u)",
            "g2_emit_sh_reg_seq(ib, NVMTL_R_00B030_SPI_SHADER_USER_DATA_PS_0 + off * 4u,",
            "ps_ud[off] = (uint32_t)(ps_desc_table_va & 0xFFFFFFFFull);",
            "ps_ud[off + 1u] = (uint32_t)(ps_desc_table_va >> 32);",
            "PS Set-0 descriptor table VA is zero",
            # Wave 18B integration: raw IB validator keeps zero fail-closed; 64B table alignment is
            # enforced with full metadata in the classifier + emitter (non-textured PS trailing pair
            # is a 4B-aligned buffer BDA, not a Set-0 table).
            "nvmtl_g2_classify_pass() and nvmtl_g2_emit_pass_ex()",
        ), 'g2_c')
        # Classifier rejects misaligned / zero per-draw overrides.
        self.assertIn("(d->ps_desc_table_va != 0ull || d->ps_desc_table_dirty != 0u)", c)
        self.assertIn("NVMTL_G2_REJECT_TEXTURE_DESC", c)

    def test_multipass_refusal_log_and_fail_mask(self) -> None:
        c = read(MP_C)
        self.check_tokens(c, (
            "static _Thread_local uint64_t mp_tls_fail_mask = 0ull;",
            "static _Thread_local uint32_t mp_tls_pass_index = 0u;",
            "uint64_t nvmtl_mp_last_fail_mask(void)",
            "void nvmtl_mp_note_skip_reason(const char *reason)",
            "static int mp_log_enabled(void)",
            'strcmp(v, "1") == 0',
            'fprintf(stderr, "nvmtl-g2: mp-refuse mp_mask=0x%llx pass=%u reason=%s\\n",',
            "mp_tls_fail_mask = mask;",
            "mp_tls_fail_mask = 0ull;",
            "mp_tls_pass_index = i;",
            # Wave 18C: GFX11 1x SPI_BARYC_CNTL whitelist {CENTER, SAMPLE}.
            '__has_include("nvmtl_gfx11_spi_baryc.h")',
            "nvmtl_gfx11_spi_baryc_valid_1x_raw",
            "SPI_BARYC_CNTL=0x%08x not in {0x00000000, 0x00020000} (GFX11 1x invariant)",
        ), 'mp_c')
        # mp_fail stores the exact TLS mask before recording telemetry/logging.
        self.assertLess(c.find("mp_tls_fail_mask = mask;"), c.find("mp_record_fallback_bits(mask);"))
        # Wave 18C: note_skip_reason records a reason without recording fallback bits or a nonzero mask.
        note = c[c.find("void nvmtl_mp_note_skip_reason(const char *reason)"):]
        note = note[:note.find("\n}\n") + 3]
        self.assertIn("mp_tls_err =", note)
        self.assertIn("mp_tls_fail_mask = 0ull;", note)
        self.assertNotIn("mp_record_fallback_bits", note)
        self.assertNotIn("mp_st_fallbacks", note)
        self.assertNotIn("mp_fail(", note)

    def test_c_tests_and_wiring(self) -> None:
        mp = read(MP_TEST)
        self.check_tokens(mp, (
            "test_wave18b_multipass_clear_prefix_chain",
            "test_wave18b_multipass_clear_prefix_negative",
            "test_wave18b_multipass_multi_rt_clear_prefix",
            "test_wave18b_multipass_depth_rt_dependency",
            "test_wave18b_multipass_refusal_log",
            "test_wave18c_baryc_whitelist_and_skip_reason",
            "w18b_make_two_pass_clear_cb",
            "nvmtl-g2: mp-refuse",
            "nvmtl_mp_last_fail_mask",
            "nvmtl_mp_note_skip_reason",
            "nvmtl_g1_shadow_diff_skip_reason_str",
            "0x00010000u",
            "0x00030000u",
            "0x00120000u",
            "0x01020000u",
        ), 'mp_test')
        g2 = read(G2_TEST)
        self.check_tokens(g2, (
            "test_wave18b_per_draw_ps_desc_table",
            "NVMTL_G2_DRAW_HAS_PS_DESC_TABLE",
            "ps_desc_table_va",
            "ps_desc_table_dirty",
        ), 'g2_test')
        # Wave 15 validator tokens must still be present (no regression of the prior contract).
        w15 = read(W15_TEST)
        self.check_tokens(w15, (
            "first multi-pass pass must begin with PKT3_CONTEXT_CONTROL at offset 0",
            "missing inter-pass PWS ACQUIRE_MEM TCP/GL1/GL2 invalidation",
            "missing inter-pass DB_DEPTH_CONTROL=0 cold-state reset",
        ), 'w15_test')

    def test_docs_and_kext_build(self) -> None:
        doc = read(DOC)
        self.check_tokens(doc, (
            "W18B-NM1",
            "Item 272",
            "SPI_BARYC_CNTL",
            "0x00020000",
            "clear-prefix",
            "depth_va",
            "ps_desc_table_va",
            "nvmtl-g2: mp-refuse",
            "nvmtl_mp_last_fail_mask",
            "fail-closed",
        ), 'doc')
        m = re.search(r"kKextBuild\s*=\s*(\d+)", read("src/phxbringup/v2/PhxV2Tables.h"))
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36", "kKextBuild must stay 36")

    def test_privacy_no_user_paths(self) -> None:
        user_prefix = "/" + "Users/"
        home_prefix = "/" + "home/"
        for rel in (MP_H, MP_C, G2_H, G2_C, PM4_C, MP_TEST, G2_TEST, W15_TEST, DOC):
            raw = read(rel)
            self.assertNotIn(user_prefix, raw, rel)
            self.assertNotIn(home_prefix, raw, rel)


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
