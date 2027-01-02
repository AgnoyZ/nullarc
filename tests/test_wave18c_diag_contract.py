#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Wave 18C W18C-NM3 (Item 273) offline diagnostics & coherency contract tests.

Verifies the W18C-NM3 deliverables from source and test tokens (the ASan/UBSan C suites run
separately):

  1. Step 1D coherency state machine:
       - failed native release (gpu_wrote == 0) restores the clean-started BOTH_CLEAN state;
       - RADV read-only vs write classification (conservative, fail-closed) wired through
         NVMTLEventSync.m -> nvmtl_vk_native_buf_after_radv_ex();
       - full-plane CPU upload clears sticky desync via mark_cpu_upload_ex(nb, full_plane),
         while the 1-argument entry stays fail-closed (full_plane = 0).
  2. Step 1C multipass SPI_BARYC_CNTL 1x whitelist {0x00000000, 0x00020000} with hex error message.
  3. Area 3.1 non-empty mp-refuse reason on shadow-diff multipass skips (nvmtl_mp_note_skip_reason
     wired on every skip path; mp_mask stays 0; fallback histograms untouched).
  4. Diagnostics under NVMTL_RENDER_G2_LOG=1: per-plane desync reject logs (no raw GPU VA),
     per-plane before/after_radv latch log, bounded blit fallback reason logs.
  5. Offline tests, docs, kKextBuild == 36, and bundle-only invariants.

Strictly offline: no live GPU probes, no Metal device creation, no sudo, no system changes.
"""
from __future__ import annotations

from pathlib import Path
import hashlib
import os
import re
import stat
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


COH_H = "src/nmplugin/nvmtl_native_buf_coh.h"
DRV_H = "src/nmplugin/nvmtl_native_driver.h"
VK_C = "src/nmplugin/nvmtl_vk.c"
EVSYNC_M = "src/nmplugin/NVMTLEventSync.m"
MP_H = "src/nmplugin/nvmtl_native_render_multipass.h"
MP_C = "src/nmplugin/nvmtl_native_render_multipass.c"
SD_H = "src/nmplugin/nvmtl_native_render_shadow_diff.h"
SD_C = "src/nmplugin/nvmtl_native_render_shadow_diff.c"
OBJS_M = "src/nmplugin/NVMTLObjects.m"
T16_C = "tests/test_wave16_nm3_coherency.c"
T18C_C = "tests/test_wave18c_coherency.c"
MP_TEST = "tests/test_native_render_multipass.c"
INT_C = "tests/test_wave18b_integration_cross_track.c"
INT_PY = "tests/test_wave18b_integration_cross_track.py"
MP_PY = "tests/test_wave18b_multipass_clear.py"
DOC = "docs/wave18c-nm3-coherency-diag.md"
FRONTEND_C = "tools/stage3_air_nir_poc/air_nir_frontend.c"
FRONTEND_PREIMAGE_SHA256 = "ddaf6d7846fa36529c0d98f3e3d7d7886f277a9cef40d31182fdc26e4078c996"
FRONTEND_FIX_SHA256 = "657c717ebb6dea880877b96bd580fa9cfc1b25689ca4aab7fafb717d3ce01791"
FRONTEND_MODE = 0o644
BUILD_DYLIB = "tools/stage3_air_nir_poc/build_dylib.sh"
BUILD_DYLIB_PREIMAGE_SHA256 = "056790048a19a2b955747e9627aa269fd96c320106880d172860dc5f1a1aebb8"
BUILD_DYLIB_FIX_SHA256 = "06520553159919c63c07b4f26e2943f973ce51ca736d745d51a2606ca755c781"
BUILD_DYLIB_MODE = 0o755
CDHASH_PY = "tools/security/gen-cdhash-manifest.py"
CDHASH_PREIMAGE_SHA256 = "3faccb9943b23fc1be39494290d71a2a2dc8d5ed1608d342c7d36d7dc4b0c9a8"
CDHASH_FIX_SHA256 = "893439a5fa43da346ad2c16d0696f85f3d18427b0b5c22cbedcfbf897b260383"
CDHASH_MODE = 0o644

# Reviewed exact (origin/main preimage, branch postimage) SHA-256 transitions.
# Every historical frontend pair is retained; Track G20-D1 adds the typed
# bare-literal (i8 switch constant) frontend fix on top of the Track G20 postimage.
ALLOWED_PROTECTED_DELTAS = {
    FRONTEND_C: (
        "100644",
        FRONTEND_MODE,
        (
            ("fcb3def935a81c793291e4d0cd8c31aeb0476a0adfb9dc629c24e826f5c94363",
             "0e14f66f7b851c888fe360825633ced8cf4a8569483465cceda656b729f16961"),
            ("68b7891cd83ff60cf1f0730360340a8219ebc7fa352de9b4fce09bbaf2679a71",
             "ddaf6d7846fa36529c0d98f3e3d7d7886f277a9cef40d31182fdc26e4078c996"),
            ("68b7891cd83ff60cf1f0730360340a8219ebc7fa352de9b4fce09bbaf2679a71",
             FRONTEND_FIX_SHA256),
            (FRONTEND_PREIMAGE_SHA256, FRONTEND_FIX_SHA256),
        ),
    ),
    BUILD_DYLIB: (
        "100755",
        BUILD_DYLIB_MODE,
        ((BUILD_DYLIB_PREIMAGE_SHA256, BUILD_DYLIB_FIX_SHA256),),
    ),
    CDHASH_PY: (
        "100644",
        CDHASH_MODE,
        ((CDHASH_PREIMAGE_SHA256, CDHASH_FIX_SHA256),),
    ),
}


def _assert_bundle_only(case: unittest.TestCase, protected_paths) -> None:
    """No protected diff passes; only verified pinned preimage->fix deltas are allowed."""
    try:
        git_dir = (ROOT / ".git").exists()
    except OSError:
        git_dir = False
    if not git_dir:
        case.skipTest("not a git checkout; diff-vs-origin/main invariant skipped")
    try:
        subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--verify", "origin/main"],
                       check=True, capture_output=True)
    except (subprocess.CalledProcessError, OSError):
        case.skipTest("origin/main ref unavailable; diff-vs-origin/main invariant skipped")

    def run_git(*args):
        return subprocess.run(
            ["git", "-C", str(ROOT), "-c", "core.fileMode=true", *args],
            capture_output=True, text=True, check=True).stdout

    def status(entries):
        return [tuple(line.split("\t", 1)) for line in entries.splitlines() if line.strip()]

    worktree = status(run_git("diff", "--no-renames", "--name-status", "origin/main", "--", *protected_paths))
    staged = status(run_git("diff", "--cached", "--no-renames", "--name-status", "origin/main", "--", *protected_paths))
    unstaged = status(run_git("diff", "--no-renames", "--name-status", "--", *protected_paths))
    untracked = [ln for ln in run_git(
        "ls-files", "--others", "--exclude-standard", "--", *protected_paths).splitlines() if ln.strip()]

    case.assertEqual(untracked, [],
                     f"bundle-only invariant violated: untracked protected files {untracked}")

    allowed_set = {("M", rel) for rel in ALLOWED_PROTECTED_DELTAS}
    for label, entries in (("worktree", worktree), ("staged", staged), ("unstaged", unstaged)):
        bad = [e for e in entries if e not in allowed_set]
        case.assertEqual(bad, [],
                         f"bundle-only invariant violated: {label} changes {bad} vs origin/main")

    staged_paths = {rel for _, rel in staged}
    changed_paths = {rel for _, rel in worktree} | staged_paths | {rel for _, rel in unstaged}
    for rel in sorted(changed_paths):
        expect_git_mode, expect_mode, transitions = ALLOWED_PROTECTED_DELTAS[rel]
        target = ROOT / rel
        try:
            st = os.lstat(target)
        except OSError:
            st = None
        case.assertTrue(st is not None and stat.S_ISREG(st.st_mode)
                        and stat.S_IMODE(st.st_mode) == expect_mode,
                        f"bundle-only invariant violated: {rel} missing, symlink or mode changed")

        tree = [ln for ln in run_git("ls-tree", "origin/main", "--", rel).splitlines() if ln.strip()]
        case.assertEqual(len(tree), 1, f"bundle-only invariant violated: origin/main {rel} entry missing")
        meta, _, path = tree[0].partition("\t")
        mode, kind, oid = meta.split()
        case.assertEqual((mode, kind, path), (expect_git_mode, "blob", rel),
                         f"bundle-only invariant violated: origin/main {rel} type/mode mismatch")
        preimage = subprocess.run(["git", "-C", str(ROOT), "cat-file", "blob", oid],
                                  capture_output=True, check=True).stdout
        preimage_sha = hashlib.sha256(preimage).hexdigest()
        matched = [pair for pair in transitions if pair[0] == preimage_sha]
        case.assertTrue(matched,
                        f"bundle-only invariant violated: wrong {rel} preimage on origin/main")
        allowed_fix_shas = {fix for _, fix in matched}

        index = [ln for ln in run_git("ls-files", "-s", "--", rel).splitlines() if ln.strip()]
        case.assertEqual(len(index), 1, f"bundle-only invariant violated: index {rel} entry missing")
        imeta, _, ipath = index[0].partition("\t")
        imode, ioid, istage = imeta.split()
        case.assertEqual((imode, istage, ipath), (expect_git_mode, "0", rel),
                         f"bundle-only invariant violated: index {rel} type/mode mismatch")
        indexed = subprocess.run(["git", "-C", str(ROOT), "cat-file", "blob", ioid],
                                 capture_output=True, check=True).stdout
        expected_index = allowed_fix_shas if rel in staged_paths else {preimage_sha}
        case.assertIn(hashlib.sha256(indexed).hexdigest(), expected_index,
                      f"bundle-only invariant violated: staged {rel} content mismatch")
        try:
            actual = hashlib.sha256(target.read_bytes()).hexdigest()
        except OSError as exc:
            case.fail(f"bundle-only invariant violated: {rel} unreadable: {exc}")
        case.assertIn(actual, allowed_fix_shas,
                      f"bundle-only invariant violated: {rel} fix content mismatch")


class Wave18cDiagContractTests(unittest.TestCase):
    def check_tokens(self, text: str, tokens, label: str) -> None:
        missing = [t for t in tokens if t not in text]
        self.assertEqual(missing, [], f"{label}: missing tokens {missing}")

    # ---- 1. Step 1D coherency state machine -----------------------------------------------------
    def test_clean_native_release_restores_both_clean(self) -> None:
        coh = read(COH_H)
        self.check_tokens(coh, (
            "uint8_t  native_started_clean;",
            "uint8_t  native_group_wrote;",
            "uint8_t  radv_started_clean;",
            "uint8_t  radv_group_wrote;",
            "c->native_started_clean = (c->state == NVMTL_COH_BOTH_CLEAN) ? 1u : 0u;",
            "c->native_group_wrote = 1u;",
            "if (c->native_started_clean && !c->native_group_wrote && c->state == NVMTL_COH_NATIVE)",
            "c->state = NVMTL_COH_BOTH_CLEAN;",
            "c->native_started_clean = 0u;",
            "c->native_group_wrote = 0u;",
        ), "nvmtl_native_buf_coh.h")
        # The restore lives inside nvmtl_coh_native_release(), not acquire.
        rel = coh[coh.index("static inline int nvmtl_coh_native_release"):]
        rel = rel[:rel.index("\n}\n") + 3]
        self.assertIn("if (c->native_started_clean && !c->native_group_wrote", rel)
        self.assertIn("c->state = NVMTL_COH_BOTH_CLEAN;", rel)
        # Overwrite-aware recovery groups are never clean-started.
        drv = read(DRV_H)
        ow = drv[drv.index("static inline void nvmtl_g2_coh_overwrite_acquire"):]
        ow = ow[:ow.index("\n}\n") + 3]
        self.assertIn("c->native_started_clean = 0u;", ow)

    def test_radv_readonly_classification_and_hooks(self) -> None:
        drv = read(DRV_H)
        self.check_tokens(drv, (
            "#define NVMTL_G2_RADV_ACCESS_UNKNOWN 0u",
            "#define NVMTL_G2_RADV_ACCESS_READ    1u",
            "#define NVMTL_G2_RADV_ACCESS_WRITE   2u",
            "static inline int nvmtl_g2_plane_lookup(",
            "static inline uint32_t nvmtl_g2_radv_plane_access(",
            "static inline int nvmtl_g2_radv_plane_wrote(",
            "void nvmtl_vk_native_buf_after_radv_ex(void *nb, int ok, int radv_wrote);",
            "void nvmtl_cb_g2_plane_mark_write(void *cb, void *native_buf);",
            "void nvmtl_cb_g2_plane_mark_read(void *cb, void *native_buf);",
            "if ((plane_flags & NVMTL_G2_PLANE_F_OVERWRITE) != 0u) return NVMTL_G2_RADV_ACCESS_WRITE;",
            "if (had_write_encoder) return NVMTL_G2_RADV_ACCESS_WRITE;",
            "if (!usage_known_read_only) return NVMTL_G2_RADV_ACCESS_UNKNOWN;",
            "return NVMTL_G2_RADV_ACCESS_READ;",
            "return (access == NVMTL_G2_RADV_ACCESS_READ) ? 0 : 1;",
        ), "nvmtl_native_driver.h")
        # Unknown (unlisted) planes never classify as READ.
        acc = drv[drv.index("static inline uint32_t nvmtl_g2_radv_plane_access"):]
        acc = acc[:acc.index("\n}\n") + 3]
        self.assertIn("if (!plane_listed) return NVMTL_G2_RADV_ACCESS_UNKNOWN;", acc)

        ev = read(EVSYNC_M)
        self.check_tokens(ev, (
            "nvmtl_g2_plane_usage_rec g2Planes[NVMTL_G2_PLANE_MAX_RECS];",
            "uint32_t g2PlaneCount;",
            "BOOL g2HadWriteEncoder;",
            "NSArray *g2WriteBufs;",
            "NSArray *g2ReadBufs;",
            "void nvmtl_cb_g2_plane_mark_write(void *cb, void *native_buf)",
            "void nvmtl_cb_g2_plane_mark_read(void *cb, void *native_buf)",
            "static int nvmtl_part_g2_plane_readonly_usage(",
            "static int nvmtl_part_g2_plane_radv_wrote(",
            "memcpy(part->g2Planes, _g2Planes, sizeof part->g2Planes);",
            "part->g2HadWriteEncoder = write_enc ? YES : NO;",
            "nvmtl_g2_plane_lookup(part->g2Planes, part->g2PlaneCount, native_buf, &flags)",
            "nvmtl_vk_native_buf_after_radv_ex(root->_g2NativeBuf, ok,",
            "nvmtl_part_g2_plane_radv_wrote(part, root->_g2NativeBuf)",
            "nvmtl_vk_native_buf_after_radv_ex(root->_g2StencilNativeBuf, ok,",
            # Conservative usage proof: Unknown / RenderTarget / ShaderWrite fail closed.
            "if (usage == 0u) return 0; /* MTLTextureUsageUnknown: fail closed */",
            "(usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) != 0u",
            "if (root->_stex || t->_stex) return 0;",
        ), "NVMTLEventSync.m")
        # Encoder classification fails closed when the sequence is overflowed / mismatched.
        self.assertIn("if (_encSeqN != 0xFFFFFFFFu && (unsigned)_encSeqN == _nEnc) {", ev)
        self.assertIn("if (_encSeq[si] != NVMTL_MIXED_ENC_KIND_RENDER) { write_enc = 1; break; }", ev)
        # Buffer-backed planes stay on the conservative after_radv() path.
        self.assertIn("nvmtl_vk_native_buf_after_radv(bb->_nativeBuf, ok);", ev)

        vk = read(VK_C) + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        self.check_tokens(vk, (
            "void nvmtl_vk_native_buf_after_radv_ex(void *p, int ok, int radv_wrote)",
            "nvmtl_g2_coh_radv_after(&nb->coh, (ok && radv_wrote) ? 1 : 0, nb->radv_map != NULL, &nb->desync)",
            "nvmtl_vk_native_buf_after_radv_ex(p, ok, 1);",
        ), "nvmtl_vk.c")
        # Non-G2 planes keep the conservative ok-only release.
        after = vk[vk.index("void nvmtl_vk_native_buf_after_radv_ex(void *p, int ok, int radv_wrote)"):]
        after = after[:after.index("\n}\n") + 3]
        self.assertIn("const int need = nvmtl_coh_radv_release(&nb->coh, ok ? 1 : 0);", after)

    def test_full_plane_cpu_upload_clears_sticky_desync(self) -> None:
        coh = read(COH_H)
        self.check_tokens(coh, (
            "static inline int nvmtl_coh_mark_full_cpu_upload(nvmtl_buf_coh *c)",
            "if (c->in_flight_native_refs != 0u || c->in_flight_radv_refs != 0u) return 0;",
            "c->state = NVMTL_COH_BOTH_CLEAN;",
        ), "nvmtl_native_buf_coh.h")
        drv = read(DRV_H)
        self.assertIn("void nvmtl_vk_native_buf_mark_cpu_upload_ex(void *nb, int full_plane);", drv)
        vk = read(VK_C) + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        self.check_tokens(vk, (
            "void nvmtl_vk_native_buf_mark_cpu_upload_ex(void *p, int full_plane)",
            "if (full_plane && nvmtl_coh_mark_full_cpu_upload(&nb->coh)) {",
            "nb->desync = 0;",
            "} else if (!nb->desync) {",
            "nvmtl_coh_mark_both_clean(&nb->coh);",
            "nvmtl_vk_native_buf_mark_cpu_upload_ex(p, 0);",
        ), "nvmtl_vk.c")
        # The 1-argument entry forwards full_plane = 0 (fail-closed for partial uploads).
        old = vk[vk.index("void nvmtl_vk_native_buf_mark_cpu_upload(void *p)"):]
        old = old[:old.index("\n}\n") + 3]
        self.assertIn("nvmtl_vk_native_buf_mark_cpu_upload_ex(p, 0);", old)
        self.assertNotIn("full_plane = 1", old)

    # ---- 2. Step 1C multipass SPI_BARYC_CNTL whitelist ------------------------------------------
    def test_multipass_baryc_whitelist(self) -> None:
        mp = read(MP_C)
        self.check_tokens(mp, (
            '#if __has_include("nvmtl_gfx11_spi_baryc.h")',
            '#include "nvmtl_gfx11_spi_baryc.h"',
            "#ifndef NVMTL_GFX11_SPI_BARYC_H",
            "#define NVMTL_GFX11_SPI_BARYC_SAMPLE          0x00020000u",
            "#define NVMTL_GFX11_SPI_BARYC_CENTER          0x00000000u",
            "nvmtl_gfx11_spi_baryc_valid_1x_raw(uint32_t cntl)",
            "nvmtl_gfx11_spi_baryc_valid(uint32_t cntl, uint32_t spi_ps_input_ena)",
            "!nvmtl_gfx11_spi_baryc_valid_1x_raw(cur_baryc_cntl)",
            "SPI_BARYC_CNTL=0x%08x not in {0x00000000, 0x00020000} (GFX11 1x invariant)",
            "if (nvmtl_gfx11_spi_baryc_valid_1x_raw(v)) {",
            # Cold-state preamble reset stays 0x00020000.
            "NVMTL_G1_SPI_BARYC_CNTL_SAMPLE_LOC) != 0) goto rollback;",
        ), "nvmtl_native_render_multipass.c")
        mph = read(MP_H)
        self.check_tokens(mph, (
            "SPI_BARYC_CNTL in {0x00000000, 0x00020000}",
            "SPI_BARYC_CNTL in {0x00000000, 0x00020000} writes (Wave 18C 1x whitelist)",
        ), "nvmtl_native_render_multipass.h")
        # No remaining equality-only check of the old invariant in multipass.c.
        self.assertNotIn("SPI_BARYC_CNTL != 0x00020000 (GFX11 sample invariant)", mp)

    # ---- 3. Area 3.1 mp-refuse skip reason ------------------------------------------------------
    def test_mp_refuse_skip_reason_wiring(self) -> None:
        mph = read(MP_H)
        self.check_tokens(mph, (
            "#define NVMTL_MP_HAS_NOTE_SKIP_REASON 1",
            "void nvmtl_mp_note_skip_reason(const char *reason);",
        ), "nvmtl_native_render_multipass.h")
        mpc = read(MP_C)
        note = mpc[mpc.index("void nvmtl_mp_note_skip_reason(const char *reason)"):]
        note = note[:note.index("\n}\n") + 3]
        self.assertIn("mp_tls_err =", note)
        self.assertIn("mp_tls_fail_mask = 0ull;", note)
        self.assertNotIn("mp_record_fallback_bits", note)
        self.assertNotIn("mp_st_fallbacks", note)
        self.assertNotIn("mp_fail(", note)

        sdh = read(SD_H)
        self.assertIn("const char *nvmtl_g1_shadow_diff_skip_reason_str(uint32_t skip_code);", sdh)
        sdc = read(SD_C)
        self.assertIn("const char *nvmtl_g1_shadow_diff_skip_reason_str(uint32_t skip_code)", sdc)
        fn = sdc[sdc.index("const char *nvmtl_g1_shadow_diff_skip_reason_str"):]
        fn = fn[:fn.index("\n}\n") + 3]
        for reason in (
            "NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED",
            "NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM",
            "NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT",
            "NVMTL_G1_DIFF_SKIP_NATIVE_SUBMIT_FAIL",
            "NVMTL_G1_DIFF_SKIP_ALLOC_FAILED",
            "NVMTL_G1_DIFF_SKIP_DISABLED",
        ):
            self.assertIn(reason, fn, f"skip reason string missing enum {reason}")

        vk = read(VK_C) + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        start = vk[vk.index("nvmtl_vk_shadow_diff_session *nvmtl_vk_native_render_multipass_shadow_diff_start("):]
        start = start[:start.index("\n}\n") + 3]
        # Every record_skip path in the multipass shadow-diff starter publishes a non-empty reason.
        rec_skips = re.findall(r"nvmtl_(?:vk_mp_shadow_diff_skip|g1_shadow_diff_record_skip)\(", start)
        self.assertGreaterEqual(len(rec_skips), 5, "expected >=5 shadow-diff skip paths")
        self.assertIn("nvmtl_vk_mp_shadow_diff_skip", vk)
        self.assertIn("nvmtl_mp_note_skip_reason(nvmtl_g1_shadow_diff_skip_reason_str(", vk)
        self.assertIn('nvmtl_mp_note_skip_reason("shadow-diff multipass capture missing");', start)
        for reason in (
            "NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED",
            "NVMTL_G1_DIFF_SKIP_NO_TARGET_GEOM",
            "NVMTL_G1_DIFF_SKIP_UNSUPPORTED_FMT",
            "NVMTL_G1_DIFF_SKIP_NATIVE_SUBMIT_FAIL",
            "NVMTL_G1_DIFF_SKIP_ALLOC_FAILED",
            "NVMTL_G1_DIFF_SKIP_DISABLED",
        ):
            self.assertIn(reason, start, f"multipass shadow-diff start missing skip path {reason}")
        # The commit-site mp-refuse line prints nvmtl_mp_last_error(); marker gates fail-mask attribution.
        objs = read(OBJS_M)
        self.assertIn('#include "nvmtl_native_render_multipass.h"', objs)
        self.assertIn("#ifdef NVMTL_MP_HAS_LAST_FAIL_MASK", objs)
        self.assertIn("nvmtl_mp_last_error()", objs)
        self.assertIn('"nvmtl-g2: mp-refuse mp_mask=0x%llx g2_mask=0x%llx reason=%s"', objs)

    # ---- 4. Diagnostics under NVMTL_RENDER_G2_LOG=1 ---------------------------------------------
    def test_g2_log_diagnostics(self) -> None:
        vk = read(VK_C) + read("src/nmplugin/nvmtl_native_vk_runtime.c")
        self.check_tokens(vk, (
            "static void nvmtl_vk_g2_desync_reject_log(",
            'nvmtl_vk_g2_desync_reject_log("g1_commit",',
            'nvmtl_vk_g2_desync_reject_log("g2_commit",',
            'nvmtl_vk_g2_desync_reject_log("mp_commit",',
            '"nvmtl-g2: coh desync reject site=%s plane=%u role=%s desync=%d coh=%s "',
            '"in_flight_native=%u in_flight_radv=%u allow_overwrite=%d"',
            "nvmtl_g2_plane_lookup(planes, n_planes, nb, &flags)",
            "uint32_t desync_logged;",
            "static void nvmtl_vk_g2_coh_latch_log(",
            '"nvmtl-g2: coh desync latch site=%s g2_surface=%d coh=%s desync=%d "',
            '"in_flight_native=%u in_flight_radv=%u has_alias=%d act=%d radv_wrote=%d"',
            "if (nb->desync_logged >= 2u) return;",
            "static void nvmtl_vk_blit_fallback_log(",
            '"nvmtl-g2: blit fallback site=%s why=%s(%d) ops=%d op0=%s candidate=%d "',
            '"src_g2=%d dst_g2=%d"',
            "nvmtl_blit_fallback_reason_name(why)",
            'nvmtl_vk_blit_fallback_log_rec("commit_plan", why, rec);',
            'nvmtl_vk_blit_fallback_log_rec("chain_plan", why, blit_rec);',
            'nvmtl_vk_blit_fallback_log_rec("chain_vmid_gate", NVMTL_BLIT_FB_VMID_GATE, blit_rec);',
            'nvmtl_vk_blit_fallback_log("external", why, NULL, -1, -1);',
        ), "nvmtl_vk.c")
        # Diagnostics must not log raw GPU VAs (no %llx of va / gpu_va in the log format strings).
        for fmt in re.findall(r'"nvmtl-g2: (?:coh|blit)[^"]*"', vk):
            self.assertNotIn("%llx", fmt, f"diagnostic format leaks a 64-bit hex value: {fmt}")
            self.assertNotIn("va=", fmt, f"diagnostic format leaks a VA field: {fmt}")
        # before_radv/after_radv log only on a newly latched desync, bounded per plane.
        before = vk[vk.index("void nvmtl_vk_native_buf_before_radv(void *p)"):]
        before = before[:before.index("\n}\n") + 3]
        self.assertIn("if (nb->desync && nb->desync_logged < 2u) {", before)
        after = vk[vk.index("void nvmtl_vk_native_buf_after_radv_ex(void *p, int ok, int radv_wrote)"):]
        after = after[:after.index("\n}\n") + 3]
        self.assertIn("if (nb->desync && !was_desync && nb->desync_logged < 2u) {", after)

    # ---- 5. Tests, docs, invariants -------------------------------------------------------------
    def test_offline_tests_and_docs(self) -> None:
        t16 = read(T16_C)
        self.check_tokens(t16, (
            "test_wave18c_clean_failure_and_readonly_radv",
            "nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed)",
            "nvmtl_coh_native_release(&c, 0)",
            "nvmtl_g2_coh_radv_after(&c, 0, 0, &fail_closed)",
        ), "test_wave16_nm3_coherency.c")
        t18 = read(T18C_C)
        self.check_tokens(t18, (
            "test_clean_native_failure_restores_both_clean",
            "test_nested_native_acquires",
            "test_radv_read_only_vs_write",
            "test_full_plane_cpu_upload",
            "test_radv_access_classifier",
            "nvmtl_coh_mark_full_cpu_upload",
            "nvmtl_g2_radv_plane_access",
            "NVMTL_G2_RADV_ACCESS_READ",
            "NVMTL_G2_RADV_ACCESS_WRITE",
        ), "test_wave18c_coherency.c")
        mp_test = read(MP_TEST)
        self.check_tokens(mp_test, (
            "test_wave18c_baryc_whitelist_and_skip_reason",
            "w18c_collect_baryc_positions",
            "nvmtl_mp_note_skip_reason",
            "nvmtl_g1_shadow_diff_skip_reason_str",
            "0x00120000u",
            "0x01020000u",
        ), "test_native_render_multipass.c")
        int_c = read(INT_C)
        self.check_tokens(int_c, (
            "test_wave18c_multipass_center_and_skip_reason",
            "NVMTL_MP_HAS_NOTE_SKIP_REASON == 1",
            "SPI_BARYC_CNTL=0x00010000 not in {0x00000000, 0x00020000}",
        ), "test_wave18b_integration_cross_track.c")
        int_py = read(INT_PY)
        self.assertIn("test_wave18c_cross_track_seams", int_py)
        mp_py = read(MP_PY)
        self.assertIn("test_wave18c_baryc_whitelist_and_skip_reason", mp_py)
        self.assertIn("nvmtl_mp_note_skip_reason", mp_py)

        doc = read(DOC)
        self.check_tokens(doc, (
            "W18C-NM3",
            "Item 273",
            "NVMTLDriver.bundle",
            "native_started_clean",
            "NVMTL_COH_BOTH_CLEAN",
            "nvmtl_g2_radv_plane_access",
            "nvmtl_vk_native_buf_after_radv_ex",
            "nvmtl_cb_g2_plane_mark_write",
            "nvmtl_vk_native_buf_mark_cpu_upload_ex",
            "0x00000000, 0x00020000",
            "nvmtl_mp_note_skip_reason",
            "NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED",
            "NVMTL_RENDER_G2_LOG=1",
            "fail-closed",
        ), "docs/wave18c-nm3-coherency-diag.md")

    def test_kext_build_and_bundle_only_invariants(self) -> None:
        tables = read("src/phxbringup/v2/PhxV2Tables.h")
        m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(m)
        self.assertEqual(m.group(1), "36", "kKextBuild must remain 36")

        forbidden = [
            "src/phxbringup", "tools/security", "tools/stage3_air_nir_poc",
            "LICENSE", "LICENSES", "THIRD_PARTY_NOTICES.md",
        ]
        _assert_bundle_only(self, forbidden)

        # Wave 18C's original bundle-only check treated every PhxAccel source
        # file as frozen. Later display/VBL fixes legitimately update this
        # userspace driver, so pin the allowed source scope to the reviewed
        # port while keeping kernel, trust, and licensing paths protected.
        allowed_phxaccel = {
            "src/phxaccel/accel/nvrm-accel.cpp",
            "src/phxaccel/accel/phx_dcn_cursor.h",
            "src/phxaccel/accel/phx_otg_vbl_pll.h",
            "src/phxaccel/accel/phx_zc_async.h",
            "src/phxaccel/accel/phxagdc.cpp",
            "src/phxaccel/accel/phxfb.cpp",
        }
        changed = subprocess.run(
            ["git", "-C", str(ROOT), "diff", "--name-only", "origin/main", "--", "src/phxaccel"],
            capture_output=True, text=True, check=True).stdout.splitlines()
        self.assertTrue(set(changed) <= allowed_phxaccel,
                        f"unexpected PhxAccel source changes: {sorted(set(changed) - allowed_phxaccel)}")

    def test_privacy_no_user_paths(self) -> None:
        user_prefix = "/" + "Users/"
        home_prefix = "/" + "home/"
        for rel in (COH_H, DRV_H, VK_C, EVSYNC_M, MP_H, MP_C, SD_H, SD_C,
                    T16_C, T18C_C, MP_TEST, INT_C, INT_PY, MP_PY, DOC):
            raw = read(rel)
            self.assertNotIn(user_prefix, raw, rel)
            self.assertNotIn(home_prefix, raw, rel)


if __name__ == "__main__":
    unittest.main(verbosity=2)
