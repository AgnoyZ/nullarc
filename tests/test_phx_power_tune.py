"""Run the phx-power-tune daemon, installer and uninstaller offline.

Every system command the scripts call is replaced through PATH, and the system paths of
install.sh / uninstall.sh are rewritten into a temporary tree (as test_install_safety.py does),
so nothing here reaches the host's sysctls, launchd or /Library.
"""
import importlib.util
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
KIT = ROOT / 'tools/phx-power-tune'
LABEL = 'local.nullarc.phx-power-tune'

# One fake answers as every command, by the name it is called under. The sysctl tree is one
# "name=value" line per node in $FAKE/sysctl; every accepted write is appended to $FAKE/writes.
# A key that starts with "_" is a direction for the fake, not a sysctl: "_ws" is the WindowServer
# pid (empty: none), "_trip" a node that changes to 1 as soon as the PM policy was written
# ("_ws": WindowServer goes away), "_refuse" a node whose writes fail.
FAKE = r"""
import os, sys
from pathlib import Path
base = Path(os.environ['FAKE'])
name = Path(sys.argv[0]).name
args = sys.argv[1:]


def tree():
    nodes = [line.split('=', 1) for line in (base / 'sysctl').read_text().splitlines()]
    return dict(nodes)


def fail(message):
    # stderr: the daemon and the installer discard it, the test shows it.
    sys.stderr.write('fake: ' + message + '\n')
    sys.exit(2)


if name == 'sysctl':
    state = tree()
    if args[:1] == ['-w']:
        refused = False
        for assignment in args[1:]:
            key, value = assignment.split('=', 1)
            if key not in state or key == state.get('_refuse'):
                sys.stderr.write("sysctl: unknown oid '" + key + "'\n")
                refused = True
                continue
            state[key] = value
            with (base / 'writes').open('a') as log:
                log.write(assignment + '\n')
            if key == 'debug.phx_pm_mode' and '_trip' in state:
                if state['_trip'] == '_ws':
                    state['_ws'] = ''
                else:
                    state[state['_trip']] = '1'
        (base / 'sysctl').write_text(
            ''.join(key + '=' + value + '\n' for key, value in state.items()))
        sys.exit(1 if refused else 0)  # the real sysctl fails on an unknown oid
    if args[:1] == ['-n']:
        if len(args) != 2:
            fail('unexpected sysctl call: ' + repr(args))
        if args[1] not in state:
            sys.stderr.write('unknown oid: ' + args[1] + '\n')
            sys.exit(1)
        print(state[args[1]])
        sys.exit(0)
    fail('unexpected sysctl call: ' + repr(args))
if name == 'pgrep':
    state = tree()
    if args in (['-x', 'WindowServer'], ['-qx', 'WindowServer']):
        if not state['_ws']:
            sys.exit(1)
        if not any(a.startswith('-q') for a in args):  # -q is silent, like the real pgrep
            print(state['_ws'])
        sys.exit(0)
    fail('unexpected pgrep call: ' + repr(args))
if name == 'id':
    if args == ['-u']:
        print(os.environ['FAKE_UID'])
        sys.exit(0)
    fail('unexpected id call: ' + repr(args))
if name == 'sleep':
    # A kill switch that appears while the daemon is still waiting for the boot to settle.
    if os.environ.get('FAKE_SLEEP_KILL'):
        Path(os.environ['FAKE_SLEEP_KILL']).touch()
    os.execv('/bin/sleep', ['/bin/sleep'] + args)
if name == 'install':
    # The real install(1) without the owner change, so the test runs unprivileged.
    rest, skip = [], False
    for arg in args:
        if skip:
            skip = False
        elif arg in ('-o', '-g'):
            skip = True
        else:
            rest.append(arg)
    os.execv('/usr/bin/install', ['/usr/bin/install'] + rest)
if name == 'chown':
    sys.exit(0)
if name == 'launchctl':
    with (base / 'launchctl').open('a') as log:
        log.write(' '.join(args) + '\n')
    sys.exit(1 if args and args[0] == 'bootout' else 0)
fail('unexpected command: ' + name + ' ' + repr(args))
"""

# A boot that finished bringing the GPU up, with nothing written yet: the sysctls of #14
# (PhxBringup build 37) and #21 (PhxCPPC) at their defaults. A node left out is refused on write
# and reads as unknown, like on a machine without that kext.
READY = {
    '_ws': '100',                       # WindowServer pid, empty: none running
    'kern.safeboot': '0',
    'debug.phx_pm_state': '1',          # 1 running; missing without #14
    'debug.phx_pm_errors': '0',
    'debug.phx_pm_gfx_max': '0',
    'debug.phx_pm_mode': '0',
    'debug.phx_pm_cg': '1',
    'debug.phx_pm_cg_state': '1',
    'debug.phx_pm_hardmin': '0',
    'debug.phx_pm_softmax': '0',
    'debug.phx_pm_gfxclk': '800',
    'debug.phx_pm_busy': '0',
    'debug.phx_pm_socket_mw': '5000',
    'debug.phx_pm_vdd_mw': '500',
    'debug.phx_pm_throttler': '0',
    'debug.phx_hang_kills': '0',
    'debug.phx_cppc_supported': '1',    # missing without #21
    'debug.phx_cppc_enable': '0',
    'debug.phx_cppc_boost': '1',
    'debug.phx_cppc_min': '-2',
    'debug.phx_cppc_max': '-2',
    'debug.phx_cppc_epp': '128',
    'debug.phx_cppc_apply': '0',
}
PM_WRITES = ['debug.phx_pm_gfx_max=0', 'debug.phx_pm_cg=1', 'debug.phx_pm_mode=1']
CPPC_WRITES = ['debug.phx_cppc_enable=1', 'debug.phx_cppc_boost=1', 'debug.phx_cppc_min=-2',
               'debug.phx_cppc_max=-2', 'debug.phx_cppc_epp=128', 'debug.phx_cppc_apply=1']
DEFAULT_WRITES = PM_WRITES + CPPC_WRITES
PM_REVERT = ['debug.phx_pm_gfx_max=0', 'debug.phx_pm_mode=0', 'debug.phx_pm_cg=0']


class Sandbox:
    """A temporary tree with the fake commands in front of PATH."""

    def __init__(self, base):
        self.base = base
        self.fake = base / 'fake'
        self.fake.mkdir()
        self.writes = self.fake / 'writes'
        self.writes.write_text('')
        self.launchctl_log = self.fake / 'launchctl'
        self.launchctl_log.write_text('')
        commands = base / 'bin'
        commands.mkdir()
        fake = commands / 'fake'
        fake.write_text('#!' + sys.executable + '\n' + FAKE)
        fake.chmod(0o755)
        for command in ('sysctl', 'pgrep', 'id', 'sleep', 'launchctl', 'install', 'chown'):
            (commands / command).symlink_to(fake)
        self.env = dict(os.environ, FAKE=str(self.fake), FAKE_UID='0', PHX_TUNE_GUARD_S='0',
                        PHX_TUNE_WAIT_MAX='2', PATH=str(commands) + ':/usr/bin:/bin')
        self.off = base / 'Users/Shared/gpu/phxpm-off'
        self.mark = base / 'var/db/phxboot.pending'
        self.log = base / 'var/log/phx-power-tune.log'
        self.conf = base / 'Library/Preferences' / (LABEL + '.conf')

    def sysctl(self, **changes):
        (self.fake / 'sysctl').write_text(
            ''.join(k + '=' + v + '\n' for k, v in dict(READY, **changes).items()))


class SyntaxTest(unittest.TestCase):

    def test_launchd_and_kit_scripts_are_byte_identical(self):
        launchd_script = ROOT / 'tools/launchd/phx-power-tune.sh'
        kit_script = KIT / 'phx-power-tune.sh'
        launchd_bytes = launchd_script.read_bytes()
        kit_bytes = kit_script.read_bytes()
        self.assertEqual(launchd_bytes, kit_bytes)
        self.assertEqual(hashlib.sha256(launchd_bytes).digest(),
                         hashlib.sha256(kit_bytes).digest())
    def test_scripts_parse_and_plist_is_valid(self):
        for script in sorted(KIT.glob('*.sh')):
            with self.subTest(script=script.name):
                subprocess.run(['bash', '-n', str(script)], check=True)
        subprocess.run(['plutil', '-lint', str(KIT / (LABEL + '.plist'))], check=True,
                       stdout=subprocess.DEVNULL)

    def test_plist_runs_the_installed_script_once_at_load(self):
        plist = json.loads(subprocess.run(
            ['plutil', '-convert', 'json', '-o', '-', str(KIT / (LABEL + '.plist'))],
            check=True, capture_output=True, text=True).stdout)
        self.assertEqual(plist['Label'], LABEL)
        self.assertIs(plist['KeepAlive'], False)
        self.assertIs(plist['RunAtLoad'], True)
        self.assertEqual(plist['ProgramArguments'],
                         ['/bin/bash', '/Library/Application Support/Nullarc/phx-power-tune.sh',
                          '--watch'])

    def test_shipped_config_matches_the_script_defaults(self):
        config = {}
        for line in (KIT / (LABEL + '.conf')).read_text().splitlines():
            line = line.split('#')[0].strip()
            if line:
                key, value = line.split('=')
                # Item 267: DYTC_BOOT_MODE is the one string key; keep/off/0/unset are the same no-op default.
                config[key] = value if key == 'DYTC_BOOT_MODE' else int(value)
        script = (KIT / 'phx-power-tune.sh').read_text()
        for key, value in config.items():
            with self.subTest(key=key):
                if key == 'DYTC_BOOT_MODE':
                    self.assertIn(value, ('', 'keep', 'off', '0'))
                    self.assertRegex(script, r'(?m)^DYTC_BOOT_MODE=""$')
                else:
                    self.assertRegex(script, r'(?m)^' + key + '=' + str(value) + r'$')
        self.assertEqual(sorted(config), sorted([
            'PM_CG', 'PM_MODE', 'PM_GFX_MIN', 'PM_GFX_MAX', 'CPPC_ENABLE', 'CPPC_BOOST', 'CPPC_MIN',
            'CPPC_MAX', 'CPPC_EPP', 'PHX_SDMA_UNHALT', 'PHX_GFXOFF', 'PMF_WATCH', 'PMF_POLL_S',
            'PMF_STAPM_FLOOR_W', 'PMF_LOAD_MIN_MW', 'PMF_THERM_CEIL_C', 'PMF_AC_LIMIT_MW',
            'PMF_BATT_LIMIT_MW', 'CPPC_BATT_MAX', 'PMF_BACKOFF_CPPC_MAX', 'PMF_HEAL_COOLDOWN_S',
            'PMF_BACKOFF_S', 'PMF_WRITE_GAP_S', 'PMF_RECOVER_W', 'PMF_BACKOFF_W',
            'PMF_ANOMALY_STREAK', 'DYTC_BOOT_MODE']))


class TuneTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.sandbox = Sandbox(Path(self._tmp.name))
        for path in (self.sandbox.off, self.sandbox.mark, self.sandbox.log, self.sandbox.conf):
            path.parent.mkdir(parents=True, exist_ok=True)

    def tearDown(self):
        self._tmp.cleanup()

    def tune(self, conf=None, uid='0', dry_run=False, kill_during_wait=False, wait_max='2', **sysctl):
        """Run the real daemon. conf=None means no config file."""
        self.sandbox.sysctl(**sysctl)
        self.sandbox.conf.unlink(missing_ok=True)
        if conf is not None:
            self.sandbox.conf.write_text(conf)
        s = self.sandbox
        s.writes.write_text('')
        s.log.unlink(missing_ok=True)
        env = dict(s.env, FAKE_UID=uid, PHX_TUNE_DRY_RUN='1' if dry_run else '0',
                   PHX_TUNE_WAIT_MAX=wait_max,
                   PHX_TUNE_CONF=str(s.conf), PHX_TUNE_OFF=str(s.off), PHX_TUNE_MARK=str(s.mark),
                   PHX_TUNE_LOG=str(s.log),
                   FAKE_SLEEP_KILL=str(s.off) if kill_during_wait else '')
        result = subprocess.run(['bash', str(KIT / 'phx-power-tune.sh')], env=env,
                                capture_output=True, text=True, timeout=30)
        log = s.log.read_text()
        # What the script prints and what it appends to its log are the same lines.
        self.assertEqual([l.split('] ', 1)[1] for l in log.splitlines()],
                         [l.split('] ', 1)[1] for l in result.stdout.splitlines()])
        self.assertEqual(result.stderr, '')
        return result, s.writes.read_text().splitlines(), log

    def check_exit_zero(self, result, log):
        self.assertEqual(result.returncode, 0, log)

    def test_defaults_apply_gpu_pm_then_cpu_cppc(self):
        result, writes, log = self.tune()
        self.check_exit_zero(result, log)
        self.assertEqual(writes, DEFAULT_WRITES)
        self.assertIn('GPU PM OK: cg=1', log)
        self.assertIn('CPU CPPC OK', log)
        self.assertTrue(log.rstrip().endswith('] done'), log)

    def test_default_config_dry_run_writes_nothing(self):
        for conf in (None, (KIT / (LABEL + '.conf')).read_text()):
            with self.subTest(config='shipped' if conf else 'built-in'):
                result, writes, log = self.tune(conf=conf, uid='501', dry_run=True)
                self.check_exit_zero(result, log)
                self.assertEqual(writes, [])
                self.assertEqual([l.split('sysctl -w ')[1] for l in log.splitlines()
                                  if 'DRY_RUN: sysctl -w ' in l], DEFAULT_WRITES)
                self.assertIn('dry-run complete', log)

    def test_custom_config_overrides_the_defaults(self):
        result, writes, log = self.tune(conf='PM_CG=0\nPM_MODE=2\nPM_GFX_MAX=1200\n'
                                         'CPPC_BOOST=0\nCPPC_MIN=44\nCPPC_EPP=192\n')
        self.check_exit_zero(result, log)
        self.assertEqual(writes, [
            'debug.phx_pm_gfx_max=1200', 'debug.phx_pm_cg=0', 'debug.phx_pm_mode=2',
            'debug.phx_cppc_enable=1', 'debug.phx_cppc_boost=0', 'debug.phx_cppc_min=44',
            'debug.phx_cppc_max=-2', 'debug.phx_cppc_epp=192', 'debug.phx_cppc_apply=1'])

    def test_cppc_can_be_switched_off(self):
        result, writes, log = self.tune(conf='CPPC_ENABLE=0\n')
        self.check_exit_zero(result, log)
        self.assertEqual(writes, PM_WRITES)
        self.assertIn('PhxCPPC skipped (supported=1, CPPC_ENABLE=0)', log)

    def test_malformed_and_out_of_range_values_keep_the_defaults(self):
        conf = '\n'.join(['# comment', '', 'PM_CG=2', 'PM_MODE=-1', 'PM_GFX_MAX=4001',
                          'PM_GFX_MAX=2700 MHz', 'PM_MODE=1+1', 'CPPC_ENABLE=',
                          'CPPC_BOOST=on', 'CPPC_MIN=-3', 'CPPC_MAX=256', 'CPPC_EPP=300',
                          'CPPC_EPP=128; reboot', 'UNKNOWN_KEY=1', 'NOVALUE'])
        result, writes, log = self.tune(conf=conf)
        self.check_exit_zero(result, log)
        self.assertEqual(writes, DEFAULT_WRITES)
        for warning in ['PM_CG out of range: 2', 'PM_MODE out of range: -1',
                        'PM_GFX_MAX out of range: 4001', 'ignoring non-integer CPPC_ENABLE=',
                        'CPPC_MIN out of range: -3', 'CPPC_MAX out of range: 256',
                        'CPPC_EPP out of range: 300', 'ignoring non-integer PM_GFX_MAX=2700MHz',
                        'ignoring non-integer PM_MODE=1+1', 'ignoring non-integer CPPC_BOOST=on',
                        'ignoring non-integer CPPC_EPP=128;reboot', 'unknown config key UNKNOWN_KEY']:
            with self.subTest(warning=warning):
                self.assertIn('WARN: ' + warning, log)
        self.assertNotIn('NOVALUE', log)

    def test_kill_switch_writes_nothing(self):
        self.sandbox.off.touch()
        result, writes, log = self.tune()
        self.check_exit_zero(result, log)
        self.assertEqual(writes, [])
        self.assertIn('kill switch present', log)
        self.assertNotIn('target config', log)

    def test_kill_switch_appearing_during_the_wait_stops_before_any_write(self):
        result, writes, log = self.tune(kill_during_wait=True, **{'debug.phx_pm_state': ''})
        self.check_exit_zero(result, log)
        self.assertEqual(writes, [])
        self.assertIn('kill switch appeared during wait', log)
        self.assertNotIn('GPU PM OK', log)

    def test_safe_boot_writes_nothing(self):
        result, writes, log = self.tune(**{'kern.safeboot': '1'})
        self.check_exit_zero(result, log)
        self.assertEqual(writes, [])
        self.assertIn('safe boot detected', log)

    def test_non_root_is_refused_before_anything_is_written(self):
        result, writes, log = self.tune(uid='501')
        self.assertEqual(result.returncode, 1)
        self.assertEqual(writes, [])
        self.assertIn('ERROR: must run as root', log)

    def test_daemon_waits_for_phxboot_windowserver_and_both_kexts(self):
        # The wait is a delay, not a gate: while phxboot is still bringing the GPU up, or
        # WindowServer or a kext's sysctl is not there, the daemon uses the whole budget. Once it
        # is over it applies what the running kexts have (pinned in the tests that follow), so a
        # boot without #14 or #21 still gets the other tuning.
        for block, sysctl in [('phxboot still pending', {}),
                              ('no WindowServer', {'_ws': ''}),
                              ('no #14 sysctls', {'debug.phx_pm_state': ''}),
                              ('no #21 sysctls', {'debug.phx_cppc_supported': ''})]:
            with self.subTest(block=block):
                self.sandbox.mark.unlink(missing_ok=True)
                if block == 'phxboot still pending':
                    self.sandbox.mark.touch()
                result, writes, log = self.tune(wait_max='2', **sysctl)
                self.check_exit_zero(result, log)
                self.assertIn('post-wait (2s)', log)
                self.assertIn('post-wait (2s): phxboot_pending=%d' % (1 if block.startswith('phxboot') else 0), log)

    def test_once_everything_is_there_it_does_not_wait(self):
        result, writes, log = self.tune()
        self.check_exit_zero(result, log)
        self.assertIn('post-wait (0s)', log)
        self.assertEqual(writes, DEFAULT_WRITES)

    def test_without_the_pm_sysctls_only_cpu_cppc_is_applied(self):
        result, writes, log = self.tune(**{'debug.phx_pm_state': ''})
        self.check_exit_zero(result, log)
        self.assertEqual(writes, CPPC_WRITES)
        self.assertIn('WARN: GPU PM skipped (pm_state=missing or the v2 startup gate refused)', log)

    def test_without_the_cppc_sysctls_only_gpu_pm_is_applied(self):
        result, writes, log = self.tune(**{'debug.phx_cppc_supported': ''})
        self.check_exit_zero(result, log)
        self.assertEqual(writes, PM_WRITES)
        self.assertIn('PhxCPPC skipped (supported=missing', log)

    def test_health_guard_reverts_gpu_pm_on_a_new_fault_or_a_dead_windowserver(self):
        for trip in ('debug.phx_pm_errors', 'debug.phx_hang_kills', '_ws'):
            with self.subTest(trip=trip):
                result, writes, log = self.tune(_trip=trip)
                self.check_exit_zero(result, log)
                self.assertIn('ERROR: GPU PM health guard tripped', log)
                self.assertEqual(writes, PM_WRITES + PM_REVERT + CPPC_WRITES)
                self.assertNotIn('GPU PM OK', log)

    def test_counters_that_were_not_zero_before_are_left_alone(self):
        for field in ('debug.phx_pm_errors', 'debug.phx_hang_kills'):
            with self.subTest(field=field):
                result, writes, log = self.tune(**{field: '1'})
                self.check_exit_zero(result, log)
                self.assertIn('non-zero pre-existing faults', log)
                self.assertEqual(writes, CPPC_WRITES)

    def test_a_write_the_kext_refuses_is_reported_and_the_rest_is_still_applied(self):
        # A kext that rejects the value: the node answers, the write fails.
        result, writes, log = self.tune(conf='PM_MODE=2\n', _refuse='debug.phx_pm_mode')
        self.check_exit_zero(result, log)
        self.assertIn('WARN: failed setting debug.phx_pm_mode', log)
        self.assertNotIn('debug.phx_pm_mode=2', writes)
        self.assertIn('debug.phx_pm_cg=1', writes)


# A fake command set for the REAL phx_v2_startup.py the daemon gates on. Its config points `commands` at
# these binaries, so the PM daemon test exercises the real tool (boot-state + pm-ready) without touching the
# host: the boot session, phx-build, phx-startup bits and the PM sysctls all come from startup-state.json.
V2_FAKE = r"""
import json, os, sys
from pathlib import Path
base = Path(os.environ['FAKE_STARTUP'])
state = json.loads((base / 'startup-state.json').read_text())
name = Path(sys.argv[0]).name
args = sys.argv[1:]
if name == 'sysctl':
    if args == ['-n', 'kern.bootsessionuuid']:
        print(state['boot'])
        sys.exit(0)
    if args and all(arg.startswith('debug.') for arg in args):
        for arg in args:
            print('%s: %s' % (arg, state['pm'].get(arg[len('debug.'):], 0)))
        sys.exit(0)
    sys.stderr.write('fake v2 sysctl: unexpected %r\n' % (args,))
    sys.exit(1)
if name == 'ioreg':
    lines = ['+-o PhxBringup  <class PhxBringup, id 0x1, registered, matched, active>',
             '  {', '    "phx-build" = %d' % state['build']]
    if state['bits'] is not None:
        lines.append('    "phx-startup" = %d' % state['bits'])
    lines.append('  }')
    print('\n'.join(lines))
    sys.exit(0)
if name == 'stat':
    print(state.get('console', 'root'))
    sys.exit(0)
sys.stderr.write('fake v2 command: unexpected %s\n' % name)
sys.exit(1)
"""

SPEC = importlib.util.spec_from_file_location("phx_v2_startup", ROOT / "tools/phx_v2_startup.py")
STARTUP = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(STARTUP)
BOOT = '11111111-2222-4333-8444-555555555555'


class V2GateTest(unittest.TestCase):
    """The real daemon entry point gating GPU PM on the real startup tool's boot-state and pm-ready."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.sandbox = Sandbox(self.base)
        for path in (self.sandbox.off, self.sandbox.mark, self.sandbox.log, self.sandbox.conf):
            path.parent.mkdir(parents=True, exist_ok=True)
        self.root = self.base / 'root'
        self.journal = self.base / 'journal'
        self.state_file = self.base / 'startup-state.json'
        self.fake = self.base / 'fakecmd'
        self.fake.write_text('#!' + sys.executable + '\n' + V2_FAKE)
        self.fake.chmod(0o755)
        self.cmds = self.base / 'fake-v2-bin'
        self.cmds.mkdir()
        for command in ('sysctl', 'ioreg', 'stat'):
            (self.cmds / command).symlink_to(self.fake)
        self.tool = self.base / 'phx_v2_startup.py'
        shutil.copy2(ROOT / 'tools/phx_v2_startup.py', self.tool)
        self.tool.chmod(0o755)          # the install map installs the runner as 0755
        self.config_path = self.base / 'startup-config.test.json'
        self.gate = self.base / 'pm-gate.conf'

    def tearDown(self):
        self._tmp.cleanup()

    def write_config(self, expect_build):
        paths = STARTUP.install_paths(str(self.root))
        config = STARTUP.normalize_config({
            'install_root': str(self.root), 'journal': str(self.journal), 'claim': True,
            'phxboot_off': str(self.sandbox.off),
            'mesboot': paths['mesboot'], 'phxctl': paths['phxctl'], 'full_sh': paths['full_sh'],
            'expect_build': expect_build,
            'commands': {'sysctl': str(self.cmds / 'sysctl'), 'ioreg': str(self.cmds / 'ioreg'),
                         'stat': str(self.cmds / 'stat')},
        })
        self.config_path.write_text(json.dumps(config))

    def seed(self, outcome):
        journal = STARTUP.BootJournal(str(self.journal))
        self.assertIsNone(journal.begin(BOOT))
        if outcome != 'running':
            journal.finish(BOOT, outcome, 'claim')

    def tune(self, bits, pm=(1, 800, 2700), build=36, expect_build=36, outcome='started',
             wait_max='2', gate=True, gate_text=None):
        state = {'boot': BOOT, 'build': build, 'bits': bits,
                 'pm': {'phx_pm_state': pm[0], 'phx_pm_dpm_min': pm[1], 'phx_pm_dpm_max': pm[2],
                        'phx_pm_gfx_temp': 40, 'phx_pm_soc_temp': 41, 'phx_pm_socket_mw': 5,
                        'phx_pm_apu_mw': 23, 'phx_pm_vdd_mw': 3, 'phx_pm_gfxclk': 800}}
        self.state_file.write_text(json.dumps(state))
        self.write_config(expect_build)
        if self.journal.exists():          # repeated subTests share one sandbox but each needs this boot
            shutil.rmtree(self.journal)
        if outcome is not None:
            self.seed(outcome)
        if gate is False:
            if self.gate.is_dir():
                shutil.rmtree(self.gate)
            else:
                self.gate.unlink(missing_ok=True)
        elif gate is True:
            self.gate.write_text(gate_text if gate_text is not None else
                                 'PHX_V2_GATE_TOOL=%s\nPHX_V2_GATE_CONFIG=%s\n'
                                 % (self.tool, self.config_path))
        # gate == 'keep': a test prepared the path itself (directory, symlink, unreadable file)
        s = self.sandbox
        s.sysctl()
        s.writes.write_text('')
        s.log.unlink(missing_ok=True)
        env = dict(s.env, FAKE_UID='0', PHX_TUNE_DRY_RUN='0', PHX_TUNE_WAIT_MAX=wait_max,
                   PHX_TUNE_CONF=str(s.conf), PHX_TUNE_OFF=str(s.off), PHX_TUNE_MARK=str(s.mark),
                   PHX_TUNE_LOG=str(s.log), PHX_TUNE_V2_GATE=str(self.gate),
                   PHX_TUNE_V2_PYTHON=sys.executable, FAKE_STARTUP=str(self.base))
        result = subprocess.run(['bash', str(KIT / 'phx-power-tune.sh')], env=env,
                                capture_output=True, text=True, timeout=60)
        log = s.log.read_text()
        self.assertEqual(result.stderr, '')
        return result, s.writes.read_text().splitlines(), log

    FULL = 1 | 2 | 4 | 8          # service + compute + gfx + PM, the contract's ready shape

    def test_healthy_boot_applies_gpu_pm_then_cppc(self):
        result, writes, log = self.tune(self.FULL)
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(writes, DEFAULT_WRITES)
        self.assertIn('v2 gate: boot-state ready:', log)
        self.assertIn('v2 gate: pm-ready:', log)
        self.assertIn('GPU PM OK', log)

    def test_missing_contract_with_a_valid_dpm_range_is_refused(self):
        # The live 701B7D47 shape: no phx-startup property but a valid-looking range. The legacy DPM-only
        # gate would apply policy here; the trial config (expect_build 36) must not.
        result, writes, log = self.tune(None)
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(writes, CPPC_WRITES)
        self.assertIn('--pm-ready rc=75', log)
        self.assertIn('startup-contract-missing', log)
        self.assertNotIn('GPU PM OK', log)
        self.assertIn('CPU CPPC OK', log)

    def test_state_one_with_dpm_zero_is_refused(self):
        result, writes, log = self.tune(1 | 2 | 4, pm=(1, 0, 0))
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(writes, CPPC_WRITES)
        self.assertIn('--pm-ready rc=75', log)
        self.assertIn('pm-bit-absent', log)
        self.assertNotIn('GPU PM OK', log)

    def test_failed_startup_this_boot_refuses_even_with_a_ready_contract(self):
        result, writes, log = self.tune(self.FULL, outcome='failed')
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(writes, CPPC_WRITES)
        self.assertIn('boot-state rc=1', log)
        self.assertNotIn('--pm-ready', log)       # a failed boot is not probed any further for policy
        self.assertNotIn('GPU PM OK', log)
        self.assertIn('CPU CPPC OK', log)

    def test_pending_startup_is_retried_then_refused(self):
        result, writes, log = self.tune(self.FULL, outcome=None)
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(writes, CPPC_WRITES)
        self.assertIn('boot-state rc=2', log)
        self.assertNotIn('GPU PM OK', log)

    def test_build34_config_keeps_the_legacy_dpm_rule(self):
        # The stable build 34 entry has no v2 contract; its config keeps the DPM-range rule.
        result, writes, log = self.tune(None, pm=(1, 800, 2700), build=34, expect_build=34)
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(writes, DEFAULT_WRITES)
        self.assertIn('v2 gate: pm-ready:', log)

    def test_without_a_gate_file_the_legacy_state_one_gate_still_applies(self):
        result, writes, log = self.tune(self.FULL, gate=False)
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(writes, DEFAULT_WRITES)
        self.assertIn('absent: keeping the legacy state==1 gate', log)
        self.assertIn('legacy state==1 gate', log)

    def test_an_unusable_gate_file_skips_gpu_pm_and_keeps_cppc(self):
        # A gate path that exists but is unusable must not silently downgrade to state==1: a half-installed
        # or wrong-path gate file must not let GPU PM run untested.
        tool, config = str(self.tool), str(self.config_path)
        not_exec = self.base / 'not-executable'
        not_exec.write_text('#!/bin/sh\nexit 0\n')
        not_exec.chmod(0o644)
        invalid = {
            'malformed line': 'PHX_V2_GATE_TOOL=%s\nPHX_V2_GATE_CONFIG=%s\nBROKEN\n' % (tool, config),
            'unknown key': 'PHX_V2_GATE_TOOL=%s\nPHX_V2_GATE_CONFIG=%s\nPHX_TUNE_CONF=/tmp/x\n'
                           % (tool, config),
            'relative tool': 'PHX_V2_GATE_TOOL=%s\nPHX_V2_GATE_CONFIG=%s\n'
                             % ('relative/tool', config),
            'relative config': 'PHX_V2_GATE_TOOL=%s\nPHX_V2_GATE_CONFIG=startup.json\n' % tool,
            'missing config key': 'PHX_V2_GATE_TOOL=%s\n' % tool,
            'tool absent': 'PHX_V2_GATE_TOOL=%s\nPHX_V2_GATE_CONFIG=%s\n'
                           % (str(self.base / 'no-tool'), config),
            'tool not executable': 'PHX_V2_GATE_TOOL=%s\nPHX_V2_GATE_CONFIG=%s\n'
                                   % (str(not_exec), config),
            'config absent': 'PHX_V2_GATE_TOOL=%s\nPHX_V2_GATE_CONFIG=%s\n'
                             % (tool, str(self.base / 'no-config')),
        }
        for name, text in invalid.items():
            with self.subTest(gate=name):
                result, writes, log = self.tune(self.FULL, gate_text=text)
                self.assertEqual(result.returncode, 0, log)
                self.assertEqual(writes, CPPC_WRITES)
                self.assertIn('WARN: unusable v2 gate path', log)
                self.assertIn('GPU PM is skipped (CPPC remains independent)', log)
                self.assertNotIn('GPU PM OK', log)
                self.assertIn('CPU CPPC OK', log)
                self.assertNotIn('absent: keeping the legacy state==1 gate', log)

    def test_a_gate_path_that_is_a_directory_or_a_dangling_symlink_is_invalid(self):
        directory = self.base / 'gate-directory'
        directory.mkdir()
        dangling = self.base / 'gate-dangling'
        dangling.symlink_to(self.base / 'missing-target')
        for name, path in (('directory', directory), ('dangling symlink', dangling)):
            with self.subTest(gate=name):
                self.gate = path
                result, writes, log = self.tune(self.FULL, gate='keep')
                self.assertEqual(result.returncode, 0, log)
                self.assertEqual(writes, CPPC_WRITES)
                self.assertIn('unusable v2 gate path', log)
                self.assertNotIn('GPU PM OK', log)
                self.assertIn('CPU CPPC OK', log)
                self.assertNotIn('absent: keeping the legacy state==1 gate', log)

    @unittest.skipIf(os.geteuid() == 0, 'root can read a mode-000 file')
    def test_an_unreadable_gate_file_is_invalid_not_legacy(self):
        self.gate.write_text('PHX_V2_GATE_TOOL=%s\nPHX_V2_GATE_CONFIG=%s\n'
                             % (self.tool, self.config_path))
        self.gate.chmod(0)
        result, writes, log = self.tune(self.FULL, gate='keep')
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(writes, CPPC_WRITES)
        self.assertIn('unusable v2 gate path', log)
        self.assertNotIn('GPU PM OK', log)

    def test_pm_ready_that_passes_without_a_ready_boot_is_not_enough(self):
        # boot-state is the first gate: a started journal is required even when pm-ready would pass.
        result, writes, log = self.tune(self.FULL, outcome='running')
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(writes, CPPC_WRITES)
        self.assertIn('boot-state rc=2', log)
        self.assertNotIn('GPU PM OK', log)


class InstallTest(unittest.TestCase):
    """The real install.sh and uninstall.sh, with their system paths inside a temporary tree."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.sandbox = Sandbox(self.base)
        for name in ('Library/LaunchDaemons', 'Library/Preferences', 'Library/Application Support'):
            (self.base / name).mkdir(parents=True)
        self.support = self.base / 'Library/Application Support/Nullarc'
        self.installed = self.support / 'phx-power-tune.sh'
        self.plist = self.base / 'Library/LaunchDaemons' / (LABEL + '.plist')
        self.kit = self.base / 'kit'
        self.kit.mkdir()
        for name in ('phx-power-tune.sh', 'install.sh', 'uninstall.sh'):
            source = (KIT / name).read_text()
            # Rewrite literals only in this isolated copy; no production path overrides.
            source = re.sub(r'/(Library|System|Users|var|tmp)/',
                            lambda match: str(self.base) + match.group(0), source)
            (self.kit / name).write_text(source)
        for name in (LABEL + '.conf', LABEL + '.plist'):
            (self.kit / name).write_bytes((KIT / name).read_bytes())

    def tearDown(self):
        self._tmp.cleanup()

    def install(self, *args, uid='0'):
        return subprocess.run(['bash', str(self.kit / 'install.sh'), *args], env=dict(
            self.sandbox.env, FAKE_UID=uid), capture_output=True, text=True, timeout=30)

    def uninstall(self, *args, uid='0'):
        return subprocess.run(['bash', str(self.kit / 'uninstall.sh'), *args], env=dict(
            self.sandbox.env, FAKE_UID=uid), capture_output=True, text=True, timeout=30)

    def launchctl(self):
        return self.sandbox.launchctl_log.read_text().splitlines()

    def test_install_refuses_without_root_and_touches_nothing(self):
        result = self.install(uid='501')
        self.assertEqual(result.returncode, 1)
        self.assertIn('ERROR: run as root', result.stderr)
        self.assertFalse(self.support.exists())
        self.assertFalse(self.sandbox.conf.exists())
        self.assertEqual(self.launchctl(), [])

    def test_uninstall_refuses_without_root_and_touches_nothing(self):
        self.sandbox.conf.write_text('PM_CG=0\n')
        result = self.uninstall('--revert-runtime', uid='501')
        self.assertEqual(result.returncode, 1)
        self.assertIn('ERROR: run as root', result.stderr)
        self.assertEqual(self.sandbox.conf.read_text(), 'PM_CG=0\n')
        self.assertEqual(self.launchctl(), [])
        self.assertEqual(self.sandbox.writes.read_text(), '')

    def test_install_bootstraps_the_daemon_and_keeps_an_existing_config(self):
        self.sandbox.conf.write_text('PM_CG=0\n')
        result = self.install()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('KEEPING EXISTING CONFIG', result.stdout)
        self.assertIn('INSTALLED AND BOOTSTRAPPED: system/' + LABEL, result.stdout)
        self.assertEqual(self.sandbox.conf.read_text(), 'PM_CG=0\n')
        self.assertInstalled()
        self.assertEqual(self.launchctl(), ['bootout system/' + LABEL, 'enable system/' + LABEL,
                                            'bootstrap system ' + str(self.plist)])

    def test_stage_installs_and_enables_for_the_next_boot_without_bootstrapping(self):
        # The trial cutover must not run the daemon on the old kernel or the current desktop: --stage keeps
        # it out of the system domain and only persists the enable bit launchd reads at the next boot.
        self.sandbox.conf.write_text('PM_CG=0\n')
        result = self.install('--stage')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('STAGED FOR NEXT BOOT (not bootstrapped): system/' + LABEL, result.stdout)
        self.assertNotIn('BOOTSTRAPPED', result.stdout)
        self.assertEqual(self.sandbox.conf.read_text(), 'PM_CG=0\n')
        self.assertInstalled()
        self.assertEqual(self.launchctl(), ['bootout system/' + LABEL, 'enable system/' + LABEL])

    def test_unknown_install_flag_is_refused_before_any_change(self):
        result = self.install('--bootstrap-now')
        self.assertEqual(result.returncode, 2)
        self.assertIn('usage:', result.stderr)
        self.assertFalse(self.support.exists())
        self.assertEqual(self.launchctl(), [])

    def assertInstalled(self):
        self.assertEqual(self.installed.read_bytes(), (self.kit / 'phx-power-tune.sh').read_bytes())
        self.assertEqual(oct(self.installed.stat().st_mode & 0o777), '0o755')
        self.assertEqual(self.plist.read_bytes(), (KIT / (LABEL + '.plist')).read_bytes())

    def test_install_writes_the_default_config_when_there_is_none(self):
        result = self.install()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.sandbox.conf.read_text(), (KIT / (LABEL + '.conf')).read_text())
        self.assertEqual(oct(self.sandbox.conf.stat().st_mode & 0o777), '0o644')
        self.assertNotIn('KEEPING', result.stdout)

    def test_reinstall_replaces_the_script_and_the_plist(self):
        self.install()
        self.installed.write_text('old\n')
        self.plist.write_text('old\n')
        result = self.install()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertInstalled()

    def test_uninstall_removes_the_daemon_its_files_and_the_runtime_is_kept(self):
        self.sandbox.sysctl(**{'debug.phx_pm_gfx_max': '1200', 'debug.phx_pm_mode': '1',
                               'debug.phx_pm_cg': '1'})
        self.install()
        (self.support / 'other').write_text('left alone\n')
        result = self.uninstall()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('UNINSTALLED: ' + LABEL, result.stdout)
        for path in (self.installed, self.sandbox.conf, self.plist):
            self.assertFalse(path.exists(), path)
        self.assertTrue((self.support / 'other').exists())  # only removed when empty
        self.assertEqual(self.launchctl()[-1], 'bootout system/' + LABEL)
        self.assertEqual(self.sandbox.writes.read_text(), '')
        self.assertNotIn('REVERTED', result.stdout)

    def test_reinstall_after_uninstall_works(self):
        self.install()
        self.uninstall()
        self.assertFalse(self.support.exists())
        result = self.install()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(self.installed.exists() and self.plist.exists())

    def test_revert_runtime_puts_the_pm_sysctls_back(self):
        self.sandbox.sysctl(**{'debug.phx_pm_gfx_max': '1200', 'debug.phx_pm_mode': '1',
                               'debug.phx_pm_cg': '1'})
        self.install()
        result = self.uninstall('--revert-runtime')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('REVERTED RUNTIME GPU PM TO DEFAULTS', result.stdout)
        self.assertEqual(self.sandbox.writes.read_text().splitlines(), PM_REVERT)


if __name__ == '__main__':
    unittest.main(verbosity=2)
