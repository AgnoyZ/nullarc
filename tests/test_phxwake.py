#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""tools/phxwake: the wake daemon compiles clean, the one-shot NVRAM record is encoded as the boot loaders read it,
and the helper scripts are well-formed. What the scripts assume about the bring-up tree (phxctl, full.sh, the
sysctls) is pinned against this fork's sources and docs/SLEEP.md.

phxwaked.c's own functions (readConf, utf16) are compiled from the file against a fake IOKit/CoreFoundation surface and
run under ASan/UBSan, so the record parser and the UTF-16 encoding are tested on the production code.

phxwake.sh itself is run, in PhxwakeScriptRuns: against fake sysctl / ioreg / killall / sleep / phxctl that stand
first on PATH, with its tree and its log pointed into a temporary directory. The fakes answer from files, so what
the script read, and every sysctl write it attempted, is on record afterwards. Nothing of the machine's own is
reached: the fixture refuses to run unless each of those tools resolves to its fake.
"""
from pathlib import Path
import os
import plistlib
import re
import subprocess
import sys
import tempfile
import time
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
        # a GPU that is still up, or switched off, or with no accelerator: nothing of the bring-up is touched. A GPU
        # that is still up gets exactly one write: the sleep is called off in the kext (docs/SLEEP.md, "A sleep
        # called off"). Its path is one `if` block, so nothing below it can run.
        self.assertIn('[ -e $G/phxboot-off ] && { echo "GPU off (kill switch): nothing to do"; exit 0; }', SCRIPT)
        self.assertIn('if [ "$v" != "0x00000000" ]; then', SCRIPT)
        still_up = SCRIPT[SCRIPT.index('if [ "$v" != "0x00000000" ]; then'):SCRIPT.index('\nfi\n', SCRIPT.index('if [ "$v" != "0x00000000" ]; then'))]
        self.assertIn('echo "GPU still up (GRBM_STATUS $v): nothing to do"', still_up)
        self.assertEqual(re.findall(r'^\s*(sysctl -w \S+)', still_up, re.M), ['sysctl -w debug.phx_s4_abort=1'])
        self.assertLess(SCRIPT.index('if [ "$v" != "0x00000000" ]; then'), SCRIPT.index('killall shutdown'))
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
        # the sysctls the fork stages rather than keeps in the baseline: those --with-s4-sleep adds
        staged = (ROOT / 'tools/upstream34_layout/s4_sleep.py').read_text() + (ROOT / 'tools/upstream34_layout/s4_sleep_uma.cpp').read_text()
        accel = (accel_dir / 'nvrm-accel.cpp').read_text() + (accel_dir / 'phxfb.cpp').read_text()
        for oid in ('phxbos_flush', 'nvaccel_iop_ok'):
            self.assertIn(oid, driver + accel, oid)
        # smu 0x1b is SetSoftMaxGfxClk, on the baseline allow-list
        self.assertIn('$P smu 0x1b 800', SCRIPT)
        abi = (ROOT / 'src/phxbringup/PhxNativeABI.h').read_text()
        self.assertIn('#define PHX_PPSMC_SetSoftMaxGfxClk     0x1Bu', abi)
        self.assertIn('case PHX_PPSMC_SetSoftMaxGfxClk:', driver)
        # every sysctl the wake script reads exists in this fork's kernel sources
        for oid in ('phxfb_zc_faults', 'phxfb_zc_state', 'phxfb_zc_flips', 'phxfb_zc_fallbacks', 'phxfb_zerocopy',
                    'nvaccel_iop_flip', 'phx_s4_abort'):
            self.assertIn(oid, driver + accel + staged, oid)
        # the wake script deliberately does not re-arm zero-copy or the hardware cursor (docs/SLEEP.md, section 2):
        # the two zero-copy flags are only ever taken away, never set, and the cursor flag is not mentioned
        writes = re.findall(r'sysctl -w (.+?)>', SCRIPT)
        self.assertEqual(writes, ['debug.phx_s4_abort=1 ', 'debug.phxfb_zerocopy=0 debug.nvaccel_iop_flip=0 ',
                                  'debug.phxbos_flush=0 ', 'debug.phxfb_wake=1 ', 'debug.nvaccelfb=9 '])
        code = chr(10).join(line.split('#')[0] for line in SCRIPT.split(chr(10)))   # without comments
        for oid in ('phxfb_zerocopy', 'nvaccel_iop_flip', 'phxfb_hwcursor', 'phxfb_zc_state', 'phxfb_zc_arm_refused'):
            self.assertNotIn(f'{oid}=1', code, oid)
        self.assertNotIn('phxfb_hwcursor', code)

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

# The fakes phxwake.sh is run against (PhxwakeScriptRuns). State is one file per oid under $FAKE_DIR, without the
# "debug." prefix. Every call is appended to `calls` and every write to `writes`. A write lands only if its oid is in
# $FAKE_WRITABLE (space separated); any other is refused, as the kernel would.
FAKE_SYSCTL = r"""#!/bin/bash
d=${FAKE_DIR:?}; w="$d/writes"
# A read of debug.phxfb_zc_flips advances the fake flip count once $FAKE_FLIP_AFTER reads have gone by, as flips do
# once the gate opens, and stops again after the FAKE_FLIP_UNTIL-th (a panel gone still); $FAKE_FAULT_AFTER reads
# after the first flip, zc_faults rises to $FAKE_FAULTS1: a fault of the lazy re-arm, which happens on a flip.
# $FAKE_NOZC=1 hides the zc_* oids, =2 the zero-copy flag's own oid as well.
if [ "$1" = -n ] && [ "$2" = debug.phxfb_zc_flips ] && [ -n "${FAKE_FLIP_AFTER:-}" ]; then
    n=$(( $(cat "$d/flips_read" 2>/dev/null || echo 0) + 1 )); echo "$n" > "$d/flips_read"
    [ "$n" -gt "$FAKE_FLIP_AFTER" ] && [ "$n" -le "${FAKE_FLIP_UNTIL:-99999}" ] && echo "$((n - FAKE_FLIP_AFTER))" > "$d/phxfb_zc_flips"
    [ -n "${FAKE_FAULTS1:-}" ] && [ "$n" -gt $((FAKE_FLIP_AFTER + ${FAKE_FAULT_AFTER:-0})) ] && echo "$FAKE_FAULTS1" > "$d/phxfb_zc_faults"
fi
echo "$*" >> "$d/calls"
if [ "$1" = -n ]; then
    k=${2#debug.}
    if [ -n "${FAKE_NOZC:-}" ] && [[ "$k" == phxfb_zc_* || ( "$FAKE_NOZC" = 2 && "$k" == phxfb_zerocopy ) ]]; then
        echo "sysctl: unknown oid '$2'" >&2; exit 1
    fi
    [ "$k" = nvaccel_iop_ok ] && { echo 12; exit 0; }
    [ -r "$d/$k" ] && { cat "$d/$k"; exit 0; }
    echo "sysctl: unknown oid '$2'" >&2; exit 1
elif [ "$1" = -w ]; then
    rc=0
    for a in "${@:2}"; do
        k=${a%%=*}; v=${a#*=}; echo "$a" >> "$w"
        case " ${FAKE_WRITABLE:-} " in *" ${k#debug.} "*) echo "$v" > "$d/${k#debug.}";; *) echo "sysctl: $a: refused" >&2; rc=1;; esac
    done
    exit $rc
fi
echo "sysctl: unknown option" >&2; exit 2
"""
FAKES = {
    'sysctl': FAKE_SYSCTL,
    'ioreg': '#!/bin/bash\n[ "${FAKE_NO_ACCEL:-0}" = 1 ] && exit 1\necho NMXAccel\n',
    'killall': '#!/bin/bash\necho "killall $*" >> "${FAKE_DIR:?}/calls"\n',
    # the sleep the script asks for, or $SLEEP_SCALE seconds if that is set (to run the bounded watch quickly)
    'sleep': '#!/bin/bash\necho "sleep $*" >> "${FAKE_DIR:?}/calls"\n/bin/sleep "${SLEEP_SCALE:-$1}"\n',
    'phxctl': '#!/bin/bash\necho "phxctl $*" >> "${FAKE_DIR:?}/calls"\n[ "$1" = regs ] && echo "0x2004: ${FAKE_GRBM:-0x00000000}"\n',
}
WAKE_WRITES = ['debug.phxbos_flush=0', 'debug.phxfb_wake=1', 'debug.nvaccelfb=9']   # a wake where all goes well
DROP = ['debug.phxfb_zerocopy=0', 'debug.nvaccel_iop_flip=0']                      # the guard, when it acts
SETTINGS_LINE = 'export HOME=/Users/Shared; G=/Users/Shared/gpu; P=$G/phxctl/phxctl'
LOG_LINE = 'exec >>/var/log/phxwake.log 2>&1'


class PhxwakeScriptRuns(unittest.TestCase):
    """phxwake.sh, run. The zero-copy guard only reads, unless DCN faults grew across the wake: then it takes the
    zero-copy flags away. A GPU that is still up gets the abort write and nothing else."""

    def setUp(self):
        self._temp = tempfile.TemporaryDirectory(prefix='phxwake-test.')
        self.base = Path(self._temp.name)
        self.state = self.base / 'state'                      # the fakes' files: oids, calls, writes, the log
        self.bin = self.base / 'bin'
        self.tree = self.base / 'gpu'                         # stands in for /Users/Shared/gpu
        for sub in (self.state, self.bin, self.tree / 'phxctl'):
            sub.mkdir(parents=True)
        for name, text in FAKES.items():
            (self.bin / name).write_text(text)
            (self.bin / name).chmod(0o755)
        (self.tree / 'phxctl' / 'phxctl').write_text(FAKES['phxctl'])
        (self.tree / 'phxctl' / 'phxctl').chmod(0o755)
        # the bring-up the script runs (bash $G/full.sh kiqsched): it latches a fault if FAKE_FULLFAULT is set
        (self.tree / 'full.sh').write_text('#!/bin/bash\necho "compute: ok"\n'
                                           '[ -n "${FAKE_FULLFAULT:-}" ] && echo "$FAKE_FULLFAULT" > "$FAKE_DIR/phxfb_zc_faults"\n')
        (self.tree / 'full.sh').chmod(0o755)
        self.reset()
        self.env = {'FAKE_DIR': str(self.state),
                    'FAKE_WRITABLE': 'phxbos_flush phxfb_wake nvaccelfb phxfb_zerocopy nvaccel_iop_flip phx_s4_abort',
                    'SLEEP_SCALE': '0.01', 'PATH': f'{self.bin}:/usr/bin:/bin'}

    def tearDown(self):
        # the detached watch must be over before its directory goes: it is bounded, and scaled to well under a second
        if not self.settle():
            subprocess.run(['/usr/bin/pkill', '-f', f'{self.bin}/'], capture_output=True)
        self._temp.cleanup()

    def reset(self):
        """The fakes' state as at a wake: counters at 0, zero-copy on (as phxboot.sh leaves it)."""
        for name in ('calls', 'writes', 'log', 'flips_read'):
            (self.state / name).write_text('')
        for oid, value in {'phxfb_zc_faults': '0', 'phxfb_zc_flips': '0', 'phxfb_zc_fallbacks': '0', 'phxfb_zc_state': '1',
                           'phxfb_zerocopy': '1', 'nvaccel_iop_flip': '1'}.items():
            (self.state / oid).write_text(value)

    WATCH_END = ('zero-copy watch: 60 s are up', 'zero-copy watch: flipped and then still, no fault',
                 'zero-copy watch: DCN faults went', 'zero-copy watch: not started')

    def watch_running(self):
        """Whether the detached watch is still at work: a fake of this fixture's is running for it. The watch shows
        itself nowhere else (it writes to the log only when it ends)."""
        out = subprocess.run(['/bin/ps', '-axo', 'command'], capture_output=True, text=True).stdout
        return out.count(str(self.bin)) > 1        # one is the ps command's own line, which names the path

    def run_wake(self, faults=0, **env):
        """One run of the real script. The only changes to its text: its tree and its log are pointed into this
        fixture's directory. The fixture refuses to run unless each tool the script calls resolves to its fake, so
        nothing of the machine's own can be reached."""
        (self.state / 'phxfb_zc_faults').write_text(str(faults))
        for name in [k for k in env if not k.startswith('FAKE_') and k not in ('SLEEP_SCALE', 'PATH')]:
            (self.state / name).write_text(str(env.pop(name)))    # a starting value for that oid
        environment = {k: str(v) for k, v in {**self.env, **env}.items() if v is not None}
        names = ' '.join(FAKES)
        resolved = subprocess.run(['/bin/bash', '-c', f'for t in {names}; do type -P "$t"; done'], env=environment,
                                  capture_output=True, text=True).stdout.split()
        self.assertEqual(resolved, [str(self.bin / name) for name in FAKES], 'a tool is not resolved to its fake')
        self.assertEqual(SCRIPT.count(SETTINGS_LINE), 1)
        self.assertEqual(SCRIPT.count(LOG_LINE), 1)
        script = (SCRIPT.replace(SETTINGS_LINE, f'export HOME={self.base}; G="$S4G"; P="$S4P"', 1)
                        .replace(LOG_LINE, f'exec >>{self.state}/log 2>&1', 1))
        self.assertNotIn('/Users/Shared', script, 'a path of the real tree is left in the script')
        self.assertEqual(SCRIPT.count('exec >>/var/log/phxwake.log'), 1)      # the one place the log is opened
        return subprocess.run(['/bin/bash', '-c', script],
                              env={**environment, 'S4G': str(self.tree), 'S4P': str(self.tree / 'phxctl' / 'phxctl')},
                              capture_output=True, text=True, timeout=60, cwd=self.base)

    @property
    def writes(self):
        """Every sysctl write the script attempted, in order."""
        return [w for line in (self.state / 'writes').read_text().split('\n') for w in line.split(' ') if w]

    @property
    def log(self):
        return (self.state / 'log').read_text()

    @property
    def calls(self):
        return (self.state / 'calls').read_text()

    def oid(self, name):
        return (self.state / name).read_text().strip()

    def polls(self):
        return self.calls.count('sleep 3')

    def settle(self):
        """Let the detached watch run to its end. Returns whether it ended by itself: one of its closing lines is
        in the log, and no fake is running for it any more."""
        for _ in range(400):
            if any(line.startswith(end) for end in self.WATCH_END for line in self.log.splitlines()):
                break                                   # it has said its last word: give it a moment to exit
            time.sleep(0.05)
        else:
            return False
        for _ in range(50):
            if not self.watch_running():
                return True
            time.sleep(0.02)
        return False

    def test_a_clean_wake_records_the_counters_and_leaves_zero_copy_alone(self):
        result = self.run_wake()
        self.assertEqual(result.returncode, 0, result.stderr)
        log = self.log
        # the four counters, before the wake's bring-up and once more after it
        self.assertRegex(log, r'zero-copy before: faults 0, state 1, flips 0, fallbacks 0')
        self.assertRegex(log, r'zero-copy after: faults 0, state 1, flips 0, fallbacks 0')
        self.assertLess(log.index('zero-copy before:'), log.index('compute: ok'))
        self.assertLess(log.index('compute: ok'), log.index('zero-copy after:'))
        # the bring-up ran, its watchdog reboot was cancelled, the clock cap was set, the three settings were made
        self.assertIn('phxctl regs 0x2004', self.calls)
        self.assertIn('killall shutdown', self.calls)
        self.assertIn('phxctl smu 0x1b 800', self.calls)
        self.assertEqual(self.writes, WAKE_WRITES)
        # no flip ever came, so the watch ran its 20 looks (3 s apart, 60 s) and ended by itself
        self.assertTrue(self.settle())
        self.assertEqual(self.polls(), 20)
        self.assertIn('zero-copy watch: 60 s are up: faults 0, state 1, flips 0, fallbacks 0', self.log)
        self.assertEqual(self.writes, WAKE_WRITES)
        self.assertEqual(self.oid('phxfb_zerocopy'), '1')

    def test_a_fault_latched_by_the_bring_up_is_dropped_by_the_script_itself(self):
        self.run_wake(FAKE_FULLFAULT='7')
        # seen at the "after" reading, before the script returns: no look needed
        self.assertEqual(self.writes, WAKE_WRITES + DROP)
        self.assertIn('zero-copy after: faults 7, state 1, flips 0, fallbacks 0', self.log)
        self.assertIn('zero-copy at wake: DCN faults went 0 -> 7, debug.phxfb_zerocopy=0 (the panel is copied from here)',
                      self.log)
        self.assertEqual(self.oid('phxfb_zerocopy'), '0')
        # the flag is gone, so there is nothing left to watch: not one look
        self.assertTrue(self.settle())
        self.assertEqual(self.polls(), 0)
        self.assertIn('zero-copy watch: not started (debug.phxfb_zerocopy is 0)', self.log)
        self.assertEqual(self.writes, WAKE_WRITES + DROP)        # and it was not written twice

    def test_a_fault_of_the_lazy_re_arm_is_dropped_by_the_watch_on_the_next_look(self):
        # The re-arm is on the first flip after the script has returned. Flips begin, three go through clean, then
        # one faults: the script itself never sees it, the watch does, on the first look after it.
        self.run_wake(FAKE_FLIP_AFTER=2, FAKE_FAULT_AFTER=3, FAKE_FAULTS1=4)
        self.assertEqual(self.writes, WAKE_WRITES)
        self.assertTrue(self.settle())
        self.assertEqual(self.writes, WAKE_WRITES + DROP)
        self.assertIn('zero-copy watch: DCN faults went 0 -> 4, debug.phxfb_zerocopy=0 (the panel is copied from here)',
                      self.log)
        self.assertEqual(self.oid('phxfb_zerocopy'), '0')
        self.assertEqual(self.polls(), 4)

    def test_a_drop_the_kernel_refuses_is_said_so(self):
        self.run_wake(FAKE_FLIP_AFTER=2, FAKE_FAULT_AFTER=3, FAKE_FAULTS1=4,
                      FAKE_WRITABLE='phxbos_flush phxfb_wake nvaccelfb')
        self.assertTrue(self.settle())
        self.assertIn('zero-copy watch: DCN faults went 0 -> 4, and the flag could not be dropped', self.log)
        self.assertEqual(self.writes[-2:], DROP)                 # it was attempted
        self.assertEqual(self.oid('phxfb_zerocopy'), '1')

    def test_a_fault_count_that_was_there_before_the_wake_is_not_this_wakes(self):
        # phxboot.sh's own runtime watcher acts on a standing count; this guard acts only on growth across the wake
        self.run_wake(faults=3, FAKE_FLIP_AFTER=2)
        self.assertTrue(self.settle())
        self.assertEqual(self.writes, WAKE_WRITES)
        self.assertIn('zero-copy before: faults 3, state 1, flips 0, fallbacks 0', self.log)
        self.assertEqual(self.oid('phxfb_zerocopy'), '1')

    def test_the_watch_waits_for_the_first_flip_however_late_it_comes(self):
        # The re-arm is on the first flip. It comes at the tenth read of the counter here (the panel was dark, or
        # the user away): until it has, nothing has been re-armed, so there is nothing to settle on.
        self.run_wake(FAKE_FLIP_AFTER=9, FAKE_FAULT_AFTER=4, FAKE_FAULTS1=6)
        self.assertTrue(self.settle())
        self.assertEqual(self.writes, WAKE_WRITES + DROP)
        self.assertIn('zero-copy watch: DCN faults went 0 -> 6', self.log)

    def test_the_watch_ends_early_once_flips_came_and_the_panel_went_still(self):
        # flips begin and then stop (the panel went still): two still looks after a flip, and the watch is content,
        # long before its bound.
        self.run_wake(FAKE_FLIP_AFTER=2, FAKE_FLIP_UNTIL=5)
        self.assertTrue(self.settle())
        self.assertIn('zero-copy watch: flipped and then still, no fault', self.log)
        self.assertLess(self.polls(), 20)
        self.assertEqual(self.writes, WAKE_WRITES)
        self.assertEqual(self.oid('phxfb_zerocopy'), '1')

    def test_with_zero_copy_off_or_absent_the_watch_is_not_started_and_nothing_is_dropped(self):
        self.run_wake(phxfb_zerocopy='0')
        self.assertTrue(self.settle())
        self.assertEqual(self.writes, WAKE_WRITES)
        self.assertIn('zero-copy watch: not started (debug.phxfb_zerocopy is 0)', self.log)
        self.assertEqual(self.polls(), 0)
        # an accelerator without the counters: every reading is n/a, which is not a number, so nothing is compared
        self.reset()
        self.run_wake(FAKE_NOZC=2, FAKE_FLIP_AFTER=2)
        self.assertTrue(self.settle())
        self.assertEqual(self.writes, WAKE_WRITES)
        self.assertIn('zero-copy before: faults n/a, state n/a, flips n/a, fallbacks n/a', self.log)
        self.assertIn('zero-copy watch: not started (debug.phxfb_zerocopy is n/a)', self.log)

    def test_gpu_still_up_writes_the_abort_and_nothing_else(self):
        self.run_wake(FAKE_GRBM='0x0000A000')
        self.assertEqual(self.writes, ['debug.phx_s4_abort=1'])
        self.assertIn('GPU still up (GRBM_STATUS 0x0000A000): nothing to do', self.log)
        self.assertNotIn('compute: ok', self.log)
        self.assertNotIn('killall', self.calls)
        self.assertEqual(self.polls(), 0)

    def test_kill_switch_and_no_accelerator_touch_nothing_at_all(self):
        (self.tree / 'phxboot-off').touch()
        self.run_wake()
        self.assertEqual(self.writes, [])
        self.assertIn('GPU off (kill switch): nothing to do', self.log)
        (self.tree / 'phxboot-off').unlink()
        self.reset()
        self.run_wake(FAKE_NO_ACCEL=1)
        self.assertEqual(self.writes, [])
        self.assertIn('no accelerator: nothing to do', self.log)
        self.assertEqual(self.calls, '')                  # not one sysctl read, not a register read

    def test_with_real_sleeps_the_script_returns_at_once_and_the_watch_ends_early_by_itself(self):
        # The one thing the scaled runs cannot show: with real 3 s sleeps the script is back in about a second, long
        # before the watch's first look, and the watch then goes on without it and ends by itself. Flips begin at the
        # second read of the counter and stop after the fifth, so the watch has two still looks and is done at 12 s.
        start = time.monotonic()
        self.run_wake(SLEEP_SCALE=None, FAKE_FLIP_AFTER=2, FAKE_FLIP_UNTIL=5)
        elapsed = time.monotonic() - start
        self.assertLess(elapsed, 2.5)
        self.assertIn('done in', self.log)
        self.assertEqual(self.polls(), 1, 'the watch has asked for its first 3 s sleep, and no more')
        self.assertTrue(self.settle())
        self.assertGreaterEqual(time.monotonic() - start, 9.0)     # two looks at least 3 s apart went by
        self.assertIn('zero-copy watch: flipped and then still, no fault', self.log)
        self.assertEqual(self.polls(), 4)
        self.assertEqual(self.writes, WAKE_WRITES)


if __name__ == '__main__':
    unittest.main()
