#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline tests for the mesboot bring-up changes of upstream PR #24 and PR #14 (tools/phxctl/mesboot.c).

  - linux_cp_init(): the CP state Linux sets before any queue is mapped (CP_MEC_DOORBELL_RANGE, CP_MAX_CONTEXT,
    CP_DEVICE_ID); MESBOOT_LEGACY_INIT=1 skips it.
  - SET_HW_RESOURCES masks as Linux hands them on this APU (16 VMIDs, two gfx queues, no oversubscription timer);
    MESBOOT_VMIDMASK / MESBOOT_GFXMASK / MESBOOT_OVERSUB put the old values back for experiments.
  - sdma_unhalt(): strictly opt-in (MESBOOT_SDMA=1), because one machine reset with SDMA running.
  - gnote(): the GRBM log is opt-in too (MESBOOT_GRBMLOG): without it no register is read, no file opened and no
    settle delay added, so the checked boot path is unchanged.

The real function bodies are compiled from the checked-in source against a recording fake of rd()/wr() and run
under ASan/UBSan. Nothing here touches a GPU: no IOKit, no hardware.
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'tools/phxctl/mesboot.c'
TEXT = SOURCE.read_text()
SEG0 = 0x1260
SEG1 = 0xA000


def function(source: str, signature: str) -> str:
    """The function whose line starts with `signature`, through its matching closing brace."""
    start = source.index(signature)
    brace = source.index('{', start)
    depth = 0
    for i in range(brace, len(source)):
        if source[i] == '{':
            depth += 1
        elif source[i] == '}':
            depth -= 1
            if depth == 0:
                return source[start:i + 1] + '\n'
    raise ValueError(signature)


class MesbootIdleTests(unittest.TestCase):
    def test_linux_cp_init_registers_and_opt_out(self):
        body = function(TEXT, 'static void linux_cp_init(')
        self.assertIn('if (env_on("MESBOOT_LEGACY_INIT"))', body)
        self.assertIn('wr(SEG0(0x1dfd), 0x450); wr(SEG0(0x1dfc), 0);', body)   # CP_MEC_DOORBELL_RANGE 0x0..0x450
        self.assertIn('wr(SEG0(0x1e4e), 7);', body)                            # CP_MAX_CONTEXT
        self.assertIn('wr(SEG0(0x1deb), 1);', body)                            # CP_DEVICE_ID
        # it runs before sched_init(): from the gfx queue's creation on, the CP does not go idle again
        sched = function(TEXT, 'static void sched_test(')
        order = [sched.index('linux_cp_init();'), sched.index('sdma_unhalt();'), sched.index('sched_init();')]
        self.assertEqual(order, sorted(order))

    def test_set_hw_resources_masks_and_overrides(self):
        sched = function(TEXT, 'static void sched_test(')
        self.assertIn('const char *vm = getenv("MESBOOT_VMIDMASK"), *gm = getenv("MESBOOT_GFXMASK");', sched)
        self.assertIn('r.vmid_mask_mmhub = vm ? (uint32_t)strtoul(vm, NULL, 0) : 0x0000ff00;', sched)
        self.assertIn('r.vmid_mask_gfxhub = r.vmid_mask_mmhub;', sched)
        self.assertIn('r.gfx_hqd_mask[0] = gm ? (uint32_t)strtoul(gm, NULL, 0) : 0x00000002;', sched)
        self.assertIn('r.compute_hqd_mask[i] = 0xc;', sched)
        self.assertIn('r.sdma_hqd_mask[0] = 0xfc;', sched)
        self.assertIn('r.oversubscription_timer = getenv("MESBOOT_OVERSUB") ? (uint32_t)strtoul(getenv("MESBOOT_OVERSUB"), NULL, 0) : 0;',
                      sched)
        self.assertNotIn('0xffffff00;', sched)   # the old masks are no longer the default
        self.assertNotIn('= 0xfffffffe;', sched)
        self.assertNotIn('oversubscription_timer = 50;', sched)

    def test_sdma_unhalt_is_strictly_opt_in(self):
        body = function(TEXT, 'static void sdma_unhalt(')
        self.assertTrue(body[body.index('{'):].lstrip('{').lstrip().startswith('if (!env_on("MESBOOT_SDMA")) return;'),
                        'the very first statement must be the opt-in check')
        self.assertIn('const uint32_t f32_orig = rd(SEG1(0x589a));', body)            # saved for fail-closed re-halt
        self.assertIn('wr(SEG1(0x589a), f32_orig & ~1u);', body)                      # SDMA0_F32_CNTL.HALT
        self.assertIn('wr(SEG0(0x001c), cntl_orig | (1u << 28));', body)              # SDMA0_CNTL
        self.assertIn('wr(SEG0(0x005c), cgcg_orig | 2u);', body)                      # SDMA0_RLC_CGCG_CTRL
        # Every write is verified; a mismatch re-halts SDMA0 and never reports success.
        self.assertIn('if ((f32 & 1u) || !(cntl & (1u << 28)) || !(cgcg & 2u)) {', body)
        self.assertIn('wr(SEG1(0x589a), f32_orig | 1u);', body)
        self.assertIn('sdma0: unhalt verify failed', body)
        self.assertEqual(TEXT.count('env_on("MESBOOT_SDMA")'), 1)   # nothing else enables it

    def test_grbm_log_is_opt_in_and_adds_no_delay_when_off(self):
        note = function(TEXT, 'static void gnote(')
        on = function(TEXT, 'static int glog_on(')
        pause = function(TEXT, 'static void gpause(')
        self.assertIn('if (!glog_on()) return;', note)                    # no file, no register read
        self.assertIn('return p && *p;', on)                             # unset or empty = off
        self.assertIn('if (glog_on()) usleep(20000);', pause)             # the settle delay is opt-in too
        self.assertNotIn('/var/log', TEXT)                               # no default system path is written
        # every note that needs a settle first uses gpause(); no bare settle sleeps remain
        self.assertNotIn('usleep(20000); gnote(', TEXT)
        self.assertNotIn('{ usleep(20000); gnote(', TEXT)

    def test_pinned_line_endings_and_checked_boot_statements_are_unchanged(self):
        # build34_exact_bootstrap_progress.py and test_build34_exact_raw_handoff.py rewrite these exact lines
        sched = function(TEXT, 'static void sched_test(')
        for line in ('   if (env_on("MESBOOT_CS")) compute_via_mes();\n',
                     '   if (env_on("MESBOOT_GFX")) gfx_via_mes();\n',
                     '   mes_submit(&r, sizeof(r), offsetof(union MESAPI_SET_HW_RESOURCES, api_status), "SET_HW_RESOURCES");\n',
                     '   mes_submit(&q, sizeof(q), offsetof(union MESAPI__QUERY_MES_STATUS, api_status), "QUERY_SCHED_STATUS");\n'):
            self.assertEqual(sched.count(line), 1, line)
        for signature in ('static void compute_via_mes(void)\n', 'static void gfx_via_mes(void)\n'):
            self.assertEqual(TEXT.count(signature), 1, signature)

    def test_real_bodies_under_sanitizers(self):
        """linux_cp_init / sdma_unhalt / gnote / gpause, with rd() and wr() recorded."""
        bodies = ''.join(function(TEXT, s) for s in ('static int glog_on(', 'static void gpause(', 'static void gnote(',
                                                     'static void linux_cp_init(', 'static void sdma_unhalt('))
        harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <assert.h>
#include <unistd.h>
// after the system headers: the real bodies' usleep()/fopen() land on the recording fakes, as the shared
// upstream34 fake-IOKit fixture renames main()
// the real usleep()/fopen()/fclose() are kept under other names, then renamed: the real bodies' calls land on fakes
static int (*const real_fclose)(FILE *) = fclose;
#define usleep fake_usleep
#define fopen fake_fopen
#define fclose fake_fclose
#define SEG0(o) (0x1260u + (o))
#define SEG1(o) (0xA000u + (o))
// registers are dword indexes end to end (PhxBringup::readRegs: r[first + i])
static uint32_t regs[0x10000]; static int reads, writes, sleeps, opens;
static uint32_t drop_write_reg;
static uint32_t rd(uint32_t r) { reads++; return regs[r & 0xffff]; }
static uint32_t wr(uint32_t r, uint32_t v) { writes++; if ((r & 0xffff) != drop_write_reg) regs[r & 0xffff] = v; return v; }
static int env_on(const char *n) { const char *v = getenv(n); return v && *v == '1'; }
static unsigned sleep_ms;
static int fake_usleep(useconds_t us) { (void)us; sleeps++; sleep_ms += 20; return 0; }
// the line gnote writes is kept in a memory stream, closed (flushed, NUL-terminated) by gnote itself
static char *logbuf; static size_t loglen;
static int fake_fclose(FILE *f) { return real_fclose(f); }
static FILE *fake_fopen(const char *path, const char *mode) {
   opens++; assert(mode && mode[0] == 'a'); assert(!strcmp(path, getenv("MESBOOT_GRBMLOG")));
   free(logbuf); logbuf = NULL; loglen = 0;
   return open_memstream(&logbuf, &loglen);
}
''' + bodies + r'''
static void reset(void) { memset(regs, 0, sizeof(regs)); reads = writes = sleeps = opens = 0; sleep_ms = 0; drop_write_reg = 0xffffffffu; free(logbuf); logbuf = NULL; loglen = 0; }
int main() {
    // linux_cp_init: four registers, exactly as Linux's gfx_v11_0_cp_gfx_start / set_doorbell_range
    reset(); linux_cp_init();
    assert(writes == 4 && reads == 0 && opens == 0 && sleeps == 0);
    assert(regs[(SEG0(0x1dfd)) & 0xffff] == 0x450 && regs[(SEG0(0x1dfc)) & 0xffff] == 0);
    assert(regs[(SEG0(0x1e4e)) & 0xffff] == 7 && regs[(SEG0(0x1deb)) & 0xffff] == 1);
    // opt-out: nothing written
    reset(); setenv("MESBOOT_LEGACY_INIT", "1", 1); linux_cp_init();
    assert(writes == 0 && opens == 0 && sleeps == 0); unsetenv("MESBOOT_LEGACY_INIT");
    // sdma_unhalt off by default: one register read for the check would be wrong too: nothing at all
    reset(); sdma_unhalt();
    assert(writes == 0 && reads == 0 && opens == 0 && sleeps == 0);
    // sdma_unhalt opt-in: HALT cleared, CNTL bit 28 set, CGCG_INT_ENABLE set; other bits kept
    reset(); regs[(SEG1(0x589a)) & 0xffff] = 0x80000001u; regs[(SEG0(0x001c)) & 0xffff] = 0x00002440u;
    regs[(SEG0(0x005c)) & 0xffff] = 0x10000000u;
    setenv("MESBOOT_SDMA", "1", 1); sdma_unhalt();
    assert(regs[(SEG1(0x589a)) & 0xffff] == 0x80000000u);
    assert(regs[(SEG0(0x001c)) & 0xffff] == 0x10002440u);   // the value Linux leaves
    assert(regs[(SEG0(0x005c)) & 0xffff] == 0x10000002u);
    assert(writes == 3); unsetenv("MESBOOT_SDMA");
    // "0" is not opt-in
    reset(); setenv("MESBOOT_SDMA", "0", 1); sdma_unhalt(); assert(writes == 0); unsetenv("MESBOOT_SDMA");
    // a dropped unhalt write fails the read-back verification and puts SDMA0 back in halt (fail closed)
    reset(); regs[(SEG1(0x589a)) & 0xffff] = 0x80000001u; drop_write_reg = SEG1(0x589a) & 0xffff;
    setenv("MESBOOT_SDMA", "1", 1); sdma_unhalt(); unsetenv("MESBOOT_SDMA");
    assert(writes == 4);   // 3 attempts + the fail-closed re-halt write
    assert(regs[(SEG1(0x589a)) & 0xffff] == 0x80000001u);   // HALT still set
    // gnote/gpause with the log off: no read, no file, no sleep
    reset(); gnote("x"); gpause();
    assert(reads == 0 && opens == 0 && sleeps == 0 && sleep_ms == 0);
    // log on (path named): gpause sleeps once, gnote reads the five GRBM/CP registers and opens the file
    reset(); setenv("MESBOOT_GRBMLOG", "/nonexistent-mesboot-grbm.log", 1); gpause(); gnote("after kiq init");
    assert(sleeps == 1 && sleep_ms == 20);
    assert(reads == 5 && opens == 1 && writes == 0);
    // one line: the step name, then GRBM, GRBM2, CPF, CP_BUSY and CP_STAT in that order
    assert(loglen > 0 && logbuf && strchr(logbuf, '\n') == logbuf + loglen - 1);
    assert(strstr(logbuf, "after kiq init") && strstr(logbuf, "GRBM 0x") && strstr(logbuf, "GRBM2 0x"));
    assert(strstr(logbuf, "CPF 0x") && strstr(logbuf, "CP_BUSY 0x") && strstr(logbuf, "CP_STAT 0x"));
    // empty value = off
    reset(); setenv("MESBOOT_GRBMLOG", "", 1); gnote("x"); gpause(); assert(reads == 0 && opens == 0 && sleeps == 0);
    unsetenv("MESBOOT_GRBMLOG");
    printf("ok\n");
}
'''
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'test.c'
            path.write_text(harness)
            binary = Path(temp) / 'test'
            built = subprocess.run(['clang', '-std=c11', '-D_DEFAULT_SOURCE', '-O1', '-g', '-fsanitize=address,undefined',
                                   '-fno-sanitize-recover=all', '-Wno-unused-function', str(path), '-o', str(binary)],
                                  capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stderr)
            # sdma_unhalt reports the state it left: HALT cleared (0x80000000) and CGCG_FENCE read from bit 11
            self.assertEqual(result.stderr, '')
            self.assertEqual(result.stdout.splitlines()[-1], 'ok')
            self.assertEqual(result.stdout.splitlines()[0], 'sdma0: f32_cntl=0x80000000 status=0x00000000 (CGCG_FENCE 0)')

    def test_compiles_cleanly_and_pmwatch_is_valid_shell(self):
        for script in ('mesboot.c',):
            result = subprocess.run(['xcrun', 'clang', '-arch', 'x86_64', '-mmacosx-version-min=12.0', '-std=c11',
                                     '-D_DEFAULT_SOURCE', '-O2', '-Wall', '-Wextra', str(SOURCE),
                                     '-framework', 'IOKit', '-framework', 'CoreFoundation', '-o', '/dev/null'],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            # only the one unused variable the upstream-34 recipe has always had (README: "remains unchanged")
            self.assertEqual([l.split('warning: ', 1)[1] for l in result.stderr.splitlines() if 'warning: ' in l],
                             ["unused variable 'val' [-Wunused-variable]"])
        pmwatch = ROOT / 'tools/phxctl/pmwatch.sh'
        self.assertTrue(pmwatch.stat().st_mode & 0o111, 'pmwatch.sh must be executable')
        self.assertEqual(subprocess.run(['bash', '-n', str(pmwatch)]).returncode, 0)


if __name__ == '__main__':
    unittest.main()
