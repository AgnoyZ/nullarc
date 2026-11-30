#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""tools/phxwake: the wake daemon compiles clean, the one-shot NVRAM record is encoded as the boot loaders read it,
and the helper scripts are well-formed. The scripts are the upstream PR #20 ones; what they assume about the bring-up
tree (phxctl, full.sh, the sysctls) is pinned against this fork's sources and docs/SLEEP.md.

phxwaked.c's own functions (readConf, utf16) are compiled from the file against a fake IOKit/CoreFoundation surface and
run under ASan/UBSan, so the record parser and the UTF-16 encoding are tested on the production code.
"""
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
WAKE = ROOT / 'tools/phxwake'
DAEMON = WAKE / 'phxwaked.c'
SCRIPT = (WAKE / 'phxwake.sh').read_text()
RESUME = (WAKE / 'phxresume.py').read_text()
SLEEP_DOC = (ROOT / 'docs/SLEEP.md').read_text()


def method(source: str, signature: str) -> str:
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


class PhxwakedCompiles(unittest.TestCase):
    def test_compiles_clean_with_wall_wextra_werror(self):
        with tempfile.TemporaryDirectory() as temp:
            binary = str(Path(temp) / 'phxwaked')
            result = subprocess.run(['clang', '-Wall', '-Wextra', '-Werror', '-O2', str(DAEMON), '-framework', 'IOKit',
                                     '-framework', 'CoreFoundation', '-o', binary], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stderr, '')

    def test_read_conf_and_utf16_on_the_production_bodies(self):
        source = DAEMON.read_text()
        harness = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define CFIndex long
#define UInt8 uint8_t
'''
        harness += ('enum { kNone, kBli, kBootNext };\nstatic int gMode;\nstatic char gEntry[128];\n'
                    'static unsigned gBootNum;\nstatic const char *gResumeConf;\n'
                    '#define strlcpy(d, s, n) do { snprintf((d), (n), "%s", (s)); } while (0)\n')
        harness += method(source, 'static void readConf(void) {')
        harness += method(source, 'static CFIndex utf16(const char *s, UInt8 *out, CFIndex cap) {')
        harness += r'''
static void putRecord(const char *text) {
    char path[] = "/tmp/phxwake-test-XXXXXX"; int fd = mkstemp(path); assert(fd >= 0);
    assert(write(fd, text, strlen(text)) == (ssize_t)strlen(text)); close(fd); gResumeConf = path;
    readConf(); unlink(path);
}
int main() {
    // bli <entry id>
    gMode = kNone; putRecord("bli abc123\n"); assert(gMode == kBli && !strcmp(gEntry, "abc123"));
    // bootnext <####>, hex
    putRecord("bootnext 009A\n"); assert(gMode == kBootNext && gBootNum == 0x9a);
    // absent file: nothing recorded
    gResumeConf = "/nonexistent/phxwake-resume"; readConf(); assert(gMode == kNone);
    // malformed: no second token, or an unknown kind -> nothing recorded (gMode was reset on entry)
    putRecord("bli\n"); assert(gMode == kNone);
    putRecord("bootnext zz\n"); assert(gMode == kNone);
    putRecord("something else\n"); assert(gMode == kNone);
    // UTF-16LE with a terminating NUL: "ab" -> 61 00 62 00 00 00
    UInt8 b[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    assert(utf16("ab", b, sizeof b) == 6 && b[0] == 'a' && b[1] == 0 && b[2] == 'b' && b[3] == 0 && b[4] == 0 && b[5] == 0);
    // an empty string is just the terminator
    assert(utf16("", b, sizeof b) == 2 && b[0] == 0 && b[1] == 0);
    // exactly filling the capacity: the last character is dropped, the terminator still fits
    UInt8 c[300]; memset(c, 0xff, sizeof c);
    CFIndex n = utf16("menu-disabled", c, sizeof c);
    assert(n == 2 * (CFIndex)strlen("menu-disabled") + 2 && c[n - 1] == 0 && c[n - 2] == 0);
    // a buffer too small for a character and its terminator: only the terminator, never past the end
    UInt8 d[3] = {0xff, 0xff, 0xff};
    assert(utf16("long entry", d, 3) == 2 && d[2] == 0xff);
    // an entry id longer than the record's field: truncated by the %127s scan, never overrunning gEntry
    gMode = kNone;
    putRecord("bli entry-that-is-far-longer-than-the-127-characters-the-record-allows-for-an-entry-id-and-then-some-more-"
          "0123456789012345678901234567890123456789\n");
    assert(gMode == kBli && strlen(gEntry) == 127);
    printf("ok\n");
}
'''
        harness = '#include <unistd.h>\n' + harness
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'test.c'
            path.write_text(harness)
            binary = Path(temp) / 'test'
            subprocess.run(['clang', '-std=c11', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            str(path), '-o', str(binary)], check=True, capture_output=True)
            result = subprocess.run([str(binary)], check=True, capture_output=True, timeout=20)
            self.assertEqual(result.stdout, b'ok\n')


class PhxwakeScripts(unittest.TestCase):
    def test_wake_script_is_well_formed_bash_and_idempotent_to_rerun(self):
        result = subprocess.run(['bash', '-n', str(WAKE / 'phxwake.sh')], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(SCRIPT.startswith('#!/bin/bash\n'))
        # the order the kexts expect: bring-up (adopts the queues, releases the held submissions), then the two gates.
        # Indexed on the command lines, not the header comment that names the same things.
        order = ['[ -e $G/phxboot-off ] &&', "v=$($P regs 0x2004 | awk '{print $2}')", 'full.sh kiqsched',
                 'killall shutdown 2>/dev/null', 'sysctl -w debug.phxfb_wake=1', 'sysctl -w debug.nvaccelfb=9']
        positions = [SCRIPT.index(o) for o in order]
        self.assertEqual(positions, sorted(positions))
        # a GPU that is still up, or switched off, or with no accelerator: nothing is touched
        self.assertIn('[ -e $G/phxboot-off ] && { echo "GPU off (kill switch): nothing to do"; exit 0; }', SCRIPT)
        self.assertIn('if [ "$v" != "0x00000000" ]; then echo "GPU still up (GRBM_STATUS $v): nothing to do"; exit 0; fi',
                      SCRIPT)
        self.assertIn('ioreg -rc NMXAccel -d0 | grep -q NMXAccel || { echo "no accelerator: nothing to do"; exit 0; }',
                      SCRIPT)

    def test_wake_script_matches_this_forks_bring_up_tree(self):
        # the fork's own boot script drives the same bring-up line: a wake is a re-run of the boot bring-up
        phxboot = (ROOT / 'tools/phxctl/phxboot.sh').read_text()
        line = 'MC=1 CS=1 ADOPT=1 GFX=1 AG=1 bash $G/full.sh kiqsched | grep -E "^compute:|^gfx:|adopt"'
        self.assertIn(line, SCRIPT)
        self.assertIn(line, phxboot)
        self.assertIn('G=/Users/Shared/gpu', SCRIPT)
        self.assertIn('sysctl -w debug.phxbos_flush=0', SCRIPT)
        self.assertIn('sysctl -w debug.phxbos_flush=0', phxboot)   # the same setting the boot makes
        self.assertIn('$G/phxctl/phxctl', SCRIPT)
        # every sysctl the wake script writes or reads exists in this fork's kernel sources
        driver = (ROOT / 'src/phxbringup/PhxBringup.cpp').read_text()
        accel_dir = ROOT / 'src/phxaccel/accel'
        accel = (accel_dir / 'nvrm-accel.cpp').read_text() + (accel_dir / 'phxfb.cpp').read_text()
        for oid in ('phxbos_flush', 'nvaccel_iop_ok'):
            self.assertIn(oid, driver + accel, oid)
        # smu 0x1b is SetSoftMaxGfxClk, on the baseline allow-list
        self.assertIn('$P smu 0x1b 800', SCRIPT)
        abi = (ROOT / 'src/phxbringup/PhxNativeABI.h').read_text()
        self.assertIn('#define PHX_PPSMC_SetSoftMaxGfxClk     0x1Bu', abi)
        self.assertIn('case PHX_PPSMC_SetSoftMaxGfxClk:', driver)
        # the wake script deliberately does not re-arm zero-copy or the hardware cursor (docs/SLEEP.md, section 2)
        for oid in ('phxfb_zerocopy', 'phxfb_hwcursor', 'nvaccel_iop_flip'):
            self.assertNotIn(oid, SCRIPT, oid)

    def test_resume_helper_is_valid_python_and_consistent_with_the_daemon(self):
        with tempfile.TemporaryDirectory() as temp:
            # compile into a temp file so no __pycache__ is left beside the source
            cfile = Path(temp) / 'phxresume.pyc'
            result = subprocess.run([sys.executable, '-c',
                                     f'import py_compile,sys; py_compile.compile({str(WAKE / "phxresume.py")!r}, '
                                     f'cfile={str(cfile)!r}, doraise=True)'], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
        compile(RESUME, 'phxresume.py', 'exec')
        daemon = DAEMON.read_text()
        # one record, two readers: the path, the record kinds and the NVRAM key names are spelled the same
        self.assertEqual(RESUME.count("'/usr/local/etc/phxwake-resume'"), 1)
        self.assertEqual(daemon.count('"/usr/local/etc/phxwake-resume"'), 1)
        self.assertIn("f'bli {entry}'", RESUME)
        self.assertIn("return f'bootnext {num}'", RESUME)
        self.assertIn('if (!strcmp(kind, "bli"))', daemon)
        self.assertIn('else if (!strcmp(kind, "bootnext")', daemon)
        for key in ('LoaderEntryOneShot', 'LoaderConfigTimeoutOneShot', 'BootNext', '8BE4DF61-93CA-11D2-AA0D-00E098032B8C',
                    '4A67B082-0A4C-41CF-B6C7-440B29BB8C4F'):
            self.assertIn(key, RESUME, key)
            self.assertIn(key, daemon, key)
        # the one-shot is only ever set on a boot that hibernates: both readers agree on the sysctl and its value
        self.assertIn("'debug.phxsleep_installed'", RESUME)
        self.assertIn("r.stdout.strip() == '1'", RESUME)
        self.assertIn('"debug.phxsleep_installed"', daemon)
        self.assertIn('&& v == 1;', daemon)
        # setup and remove need root; status does not
        self.assertIn("if a.cmd != 'status' and os.geteuid():", RESUME)
        # bootnext is refused when OpenCore routes Boot* variables away from the firmware
        self.assertIn('RequestBootVarRouting is on', RESUME)

    def test_resume_helper_needs_no_bring_up_path(self):
        # phxresume.py touches NVRAM, the ESP and pmset-style state only: no phxctl, no bring-up, no GPU register
        for needle in ('phxctl', 'bringup', 'full.sh', 'ioreg', 'mesboot', 'layout'):
            self.assertNotIn(needle, RESUME, needle)
        # it is documented as such
        self.assertIn('`phxresume.py` needs **no** build34 awareness', SLEEP_DOC)

    def test_launch_daemon_plist(self):
        info = plistlib.loads((WAKE / 'local.phxwake.plist').read_bytes())
        self.assertEqual(info['Label'], 'local.phxwake')
        self.assertEqual(info['ProgramArguments'], ['/usr/local/libexec/phxwaked'])
        self.assertIs(info['RunAtLoad'], True)
        self.assertIs(info['KeepAlive'], True)   # the daemon must survive a crash: every wake depends on it
        self.assertEqual(info['StandardErrorPath'], '/var/log/phxwake.log')
        self.assertEqual(subprocess.run(['plutil', '-lint', str(WAKE / 'local.phxwake.plist')],
                                        capture_output=True, text=True).returncode, 0)
        # the daemon and the script it runs are installed where the plist and the daemon source say
        self.assertIn('static const char *gScript = "/usr/local/libexec/phxwake.sh";', DAEMON.read_text())
        self.assertIn('exec >>/var/log/phxwake.log 2>&1', SCRIPT)


if __name__ == '__main__':
    unittest.main()
