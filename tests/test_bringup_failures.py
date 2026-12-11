#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""bringup5.sh takes the PSP TOC/TMR addresses from the admitted layout, before any hardware write or the watchdog.

The script never hardcodes them (a wrong TMR address bypasses the IOMMU and lands in someone else's memory): it
reads `phxctl layout`, which prints only what build34's geometry admitted, and writes exactly those words. The
geometry itself (zero, unaligned, wrong MC base, too small) is refused inside phxctl before it prints a word --
tests/test_upstream34_layout.py covers that; this file covers the script's own contract: six numeric words, no
more, a successful query, all before the watchdog or the first register write, or exit 75.
Every system command is a recording stub; phxctl's answers come from the test.
"""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / 'tools/phxctl/bringup5.sh'
COMMANDS = ('phxctl', 'shutdown', 'killall', 'grep', 'tail', 'sleep', 'nohup')

# one stub for every command the script runs: phxctl answers from LAYOUT (or fails on a named subcommand), the rest
# is recorded and succeeds
STUB = """#!/bin/bash
printf '%s %s\\n' "$(basename "$0")" "$*" >> "$EVENTS"
case "$(basename "$0")" in
    phxctl)
        case " $* " in *" ${FAIL_ON:-__none__} "*) exit "${FAIL_STATUS:-1}" ;; esac
        if [ "$1" = layout ]; then printf '%s\\n' "$LAYOUT"; exit "${LAYOUT_STATUS:-0}"; fi ;;
    nohup) exec "$@" ;;   # the watchdog arm: bash -c 'nohup shutdown -r +3 &' must reach the shutdown stub
    killall) exit 0 ;;
esac
exit 0
"""

# tocMC, tmrMC, tmrPhysical: the live Radeon 780M layout (fb-phys 0x6A04000000, mc-base 0x8000000000)
LIVE = (0x804000000, 0x808000000, 0x6A0C000000)


def layout_line(layout):
    toc, tmr, phys = layout
    return '%d %d %d %d %d %d' % (toc & 0xffffffff, toc >> 32, tmr & 0xffffffff, tmr >> 32,
                                  phys & 0xffffffff, phys >> 32)


class BringupFailureTest(unittest.TestCase):
    def run_script(self, layout=LIVE, layout_status=0, extra='', fail_on='', fail_status=1, layout_text=None):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            home = base / 'home'
            commands = base / 'commands'
            (home / 'gpu/phxctl').mkdir(parents=True)   # bringup5.sh runs ~/gpu/phxctl/phxctl by path
            commands.mkdir()
            events = base / 'events'
            stub = base / 'stub'
            stub.write_text(STUB)
            stub.chmod(0o755)
            # the stub tells its caller by its own name: one copy per command (phxctl by the path the script runs,
            # everything else first on PATH)
            for cmd in COMMANDS:
                (commands / cmd).write_text(STUB)
                (commands / cmd).chmod(0o755)
            shutil.copy2(stub, home / 'gpu/phxctl/phxctl')
            script = home / 'bringup5.sh'
            script.write_text(SCRIPT.read_text().replace('SUDO=""; [ "$(id -u)" = 0 ] || SUDO=sudo', 'SUDO=""'))
            result = subprocess.run(
                ['bash', str(script), 'kiqsched'], capture_output=True, text=True, timeout=10,
                env=dict(os.environ, PATH='%s:/usr/bin:/bin' % commands, HOME=str(home), EVENTS=str(events),
                         LAYOUT=layout_text if layout_text is not None else layout_line(layout) + extra,
                         LAYOUT_STATUS=str(layout_status), FAIL_ON=fail_on, FAIL_STATUS=str(fail_status)))
            calls = events.read_text().splitlines()
            phxctl = [line.split()[1:] for line in calls if line.startswith('phxctl ')]
            return result.returncode, calls, phxctl, result.stderr

    def test_toc_and_tmr_come_from_the_admitted_layout(self):
        for layout in (LIVE, (0x904000000, 0x908000000, 0x17E8000000)):
            with self.subTest(layout=layout):
                toc, tmr, phys = layout
                rc, calls, phxctl, err = self.run_script(layout=layout)
                self.assertEqual(rc, 0, err)
                raw = [[int(a, 0) for a in args[1:]] for args in phxctl if args[0] == 'raw']
                self.assertIn([0x20, toc & 0xffffffff, toc >> 32, 0x900, 0, 0, 0], raw)
                self.assertIn([0x5, tmr & 0xffffffff, tmr >> 32, 0x4000000, 0x2, phys & 0xffffffff, phys >> 32], raw)
                # the layout is read before anything touches the hardware or arms the watchdog
                self.assertEqual(phxctl[0][0], 'layout')
                self.assertLess(calls.index('phxctl layout'),
                                next(i for i, c in enumerate(calls) if c.startswith('shutdown')))

    def test_unprintable_layout_aborts_before_hardware_or_watchdog(self):
        # a phxctl that prints nothing (it refused the registry: exit 74/75, or no line at all)
        for layout_status, text in ((74, ''), (75, ''), (0, ''), (1, '1 2 3 4 5 6')):
            with self.subTest(layout_status=layout_status, text=text):
                rc, calls, phxctl, err = self.run_script(layout_status=layout_status, layout_text=text)
                self.assertNotEqual(rc, 0, err)
                self.assertEqual(phxctl, [['layout']])
                self.assertFalse(any(c.startswith(('shutdown', 'killall')) for c in calls), calls)

    def test_extra_layout_fields_abort(self):
        # a newer phxctl printing more than the six words: the script refuses rather than guessing which is which
        rc, calls, phxctl, err = self.run_script(extra=' 99')
        self.assertEqual(rc, 75, err)
        self.assertEqual(phxctl, [['layout']])
        self.assertFalse(any(c.startswith(('shutdown', 'killall')) for c in calls), calls)

    def test_non_numeric_layout_field_aborts(self):
        # phxctl printing something that is not six numbers: refused before any shell arithmetic runs on it
        rc, calls, phxctl, err = self.run_script(layout_text='x 1 2 3 4 5')
        self.assertEqual(rc, 75, err)
        self.assertEqual(phxctl, [['layout']])
        self.assertFalse(any(c.startswith(('shutdown', 'killall')) for c in calls), calls)

    def test_psp_create_failure_aborts_before_firmware(self):
        rc, calls, phxctl, err = self.run_script(fail_on='create', fail_status=7)
        self.assertEqual(rc, 7, err)
        self.assertFalse(any(args[0] in ('stage', 'loadfw', 'autoload', 'smu') for args in phxctl), phxctl)
        # no EXIT cleanup: a failure after the watchdog was armed leaves the 3-minute reboot in place (the fail-safe)
        self.assertFalse(any(c.startswith('killall') for c in calls))
        self.assertTrue(any(c.startswith('shutdown') for c in calls))


if __name__ == '__main__':
    unittest.main()
