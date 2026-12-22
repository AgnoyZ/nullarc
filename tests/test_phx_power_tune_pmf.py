#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline end-to-end tests for the Item 245 resident PMF/EC guard in phx-power-tune.sh.

Every system command the script calls is replaced through PATH (sysctl, ioreg, pmset, pgrep, id,
sleep, date) and all paths are redirected into a temporary tree. The fake `sleep` advances the
scenario's poll index so multi-poll watch behavior is deterministic and instant.
"""
from pathlib import Path
import json
import os
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
KIT = ROOT / 'tools/phx-power-tune'
LABEL = 'local.nullarc.phx-power-tune'

FAKE = r'''#!/bin/bash
set -u
base="${FAKE:?}"
name="$(basename "$0")"
args=("$@")

sysctl_get() {
    local key="$1" line k v
    printf '%s\n' "$key" >> "$base/reads"
    while IFS= read -r line; do
        k="${line%%=*}"
        v="${line#*=}"
        if [ "$k" = "$key" ]; then
            printf '%s\n' "$v"
            return 0
        fi
    done < "$base/sysctl"
    return 1
}

sysctl_set() {
    local key="$1" val="$2" line k found=0
    local tmp="$base/sysctl.tmp"
    : > "$tmp"
    while IFS= read -r line; do
        k="${line%%=*}"
        if [ "$k" = "$key" ]; then
            printf '%s=%s\n' "$key" "$val" >> "$tmp"
            found=1
        else
            printf '%s\n' "$line" >> "$tmp"
        fi
    done < "$base/sysctl"
    if [ "$found" = "0" ]; then
        rm -f "$tmp"
        return 1
    fi
    mv "$tmp" "$base/sysctl"
    return 0
}

sysctl_del() {
    local key="$1" line k
    local tmp="$base/sysctl.tmp"
    : > "$tmp"
    while IFS= read -r line; do
        k="${line%%=*}"
        [ "$k" = "$key" ] || printf '%s\n' "$line" >> "$tmp"
    done < "$base/sysctl"
    mv "$tmp" "$base/sysctl"
}

apply_poll() {
    local want="$1" line idx pwr overrides flags kv k v oldifs
    [ -f "$base/scenario" ] || return 0
    while IFS= read -r line; do
        IFS='|' read -r idx pwr overrides flags <<< "$line"
        if [ "$idx" = "$want" ]; then
            printf '%s\n' "$pwr" > "$base/power"
            oldifs="$IFS"
            IFS=';'
            for kv in $overrides; do
                [ -n "$kv" ] || continue
                k="${kv%%=*}"
                v="${kv#*=}"
                if [ -z "$v" ]; then
                    sysctl_del "$k"
                else
                    sysctl_set "$k" "$v" || true
                fi
            done
            IFS="$oldifs"
            case "$flags" in
                *touch_off*) touch "$FAKE_OFF" ;;
            esac
            return 0
        fi
    done < "$base/scenario"
    return 0
}

case "$name" in
    sysctl)
        if [ "${args[0]:-}" = "-n" ]; then
            [ "${#args[@]}" -eq 2 ] || exit 2
            if ! sysctl_get "${args[1]}"; then
                printf 'unknown oid: %s\n' "${args[1]}" >&2
                exit 1
            fi
            exit 0
        fi
        if [ "${args[0]:-}" = "-w" ]; then
            rc=0
            for assignment in "${args[@]:1}"; do
                key="${assignment%%=*}"
                val="${assignment#*=}"
                if sysctl_set "$key" "$val"; then
                    printf '%s\n' "$assignment" >> "$base/writes"
                else
                    printf "sysctl: unknown oid '%s'\n" "$key" >&2
                    rc=1
                fi
            done
            exit "$rc"
        fi
        exit 2 ;;
    ioreg)
        if [ ! -e "$base/ioreg_empty" ]; then
            if [ "$(cat "$base/power")" = "ac" ]; then conn=Yes; else conn=No; fi
            printf '+-o AppleSmartBattery  <class AppleSmartBattery, id 0x1>\n'
            printf '    {\n'
            printf '      "AdapterDetails" = {"Watts"=60,"SerialNumber"=1,"AdapterID"=256}\n'
            printf '      "ExternalConnected" = %s\n' "$conn"
            printf '    }\n'
        fi
        exit 0 ;;
    pmset)
        if [ "${args[0]:-}" = "-g" ] && [ "${args[1]:-}" = "batt" ]; then
            if [ "$(cat "$base/power")" = "ac" ]; then
                printf "Now drawing from 'AC Power'\n"
            else
                printf "Now drawing from 'Battery Power'\n"
            fi
            printf ' -InternalBattery-0 (id=1)\t80%%; discharging; 2:00 remaining present: true\n'
        fi
        exit 0 ;;
    pgrep)
        ws="$(sysctl_get _ws || true)"
        if [ "${args[0]:-}" = "-x" ] || [ "${args[0]:-}" = "-qx" ]; then
            [ -n "$ws" ] || exit 1
            if [ "${args[0]}" != "-qx" ]; then printf '%s\n' "$ws"; fi
            exit 0
        fi
        exit 1 ;;
    id)
        printf '%s\n' "${FAKE_UID:-0}"
        exit 0 ;;
    date)
        if [ "${args[0]:-}" = "+%s" ]; then
            cat "$base/now"
        else
            printf '2026-12-22 00:00:00\n'
        fi
        exit 0 ;;
    sleep)
        secs="${args[0]:-0}"
        now="$(cat "$base/now")"
        now=$((now + secs))
        printf '%s\n' "$now" > "$base/now"
        if [ "$secs" = "${FAKE_POLL_S:-3}" ]; then
            poll="$(cat "$base/poll")"
            poll=$((poll + 1))
            printf '%s\n' "$poll" > "$base/poll"
            apply_poll "$poll"
        fi
        exit 0 ;;
esac
printf 'fake: unexpected command %s %s\n' "$name" "${args[*]:-}" >&2
exit 2
'''

BASE = {
    '_ws': '100',
    'kern.safeboot': '0',
    'debug.phx_pm_state': '1',
    'debug.phx_pm_errors': '0',
    'debug.phx_pm_gfx_max': '0',
    'debug.phx_pm_gfx_min': '0',
    'debug.phx_pm_mode': '0',
    'debug.phx_pm_cg': '1',
    'debug.phx_pm_cg_state': '1',
    'debug.phx_pm_hardmin': '0',
    'debug.phx_pm_softmax': '0',
    'debug.phx_pm_gfxclk': '800',
    'debug.phx_pm_busy': '0',
    'debug.phx_pm_socket_mw': '12000',
    'debug.phx_pm_vdd_mw': '500',
    'debug.phx_pm_throttler': '0',
    'debug.phx_pm_stapm_cur_mw': '50',
    'debug.phx_pm_stapm_opn_mw': '54',
    'debug.phx_pm_soc_temp': '4200',
    'debug.phx_pm_gfx_temp': '4100',
    'debug.phx_smc_temp_mc': '43000',
    'debug.phx_hang_kills': '0',
    'debug.phx_uma_vram_faults': '0',
    'debug.phxfb_zc_faults': '0',
    'debug.phx_cppc_supported': '1',
    'debug.phx_cppc_enable': '0',
    'debug.phx_cppc_boost': '1',
    'debug.phx_cppc_min': '-2',
    'debug.phx_cppc_max': '-2',
    'debug.phx_cppc_epp': '128',
    'debug.phx_cppc_apply': '0',
    'debug.phx_pmf_supported': '1',
    'debug.phx_pmf_dytc_ver': '1283',
    'debug.phx_pmf_dytc_status': '65746',
    'debug.phx_pmf_dytc_mode': '65746',
    'debug.phx_pmf_dytc_reassert': '0',
    'debug.phx_pmf_alib_mw': '0',
    'debug.phx_pmf_applies': '0',
    'debug.phx_pmf_errors': '0',
    'debug.phx_pmf_rejected': '0',
    'debug.phx_pmf_last_err': '0',
    'debug.phx_pmf_disarmed': '0',
}
BOOT_WRITES = [
    'debug.phx_pm_gfx_max=0', 'debug.phx_pm_cg=1', 'debug.phx_pm_mode=1',
    'debug.phx_cppc_enable=1', 'debug.phx_cppc_boost=1', 'debug.phx_cppc_min=-2',
    'debug.phx_cppc_max=-2', 'debug.phx_cppc_epp=128', 'debug.phx_cppc_apply=1',
]


class Harness:
    def __init__(self, base):
        self.base = base
        self.fake = base / 'fake'
        self.fake.mkdir()
        self.bin = base / 'bin'
        self.bin.mkdir()
        script = self.bin / 'fake'
        script.write_text(FAKE)
        script.chmod(0o755)
        for cmd in ('sysctl', 'ioreg', 'pmset', 'pgrep', 'id', 'sleep', 'date'):
            (self.bin / cmd).symlink_to(script)
        self.off = base / 'Users/Shared/gpu/phxpm-off'
        self.mark = base / 'var/db/phxboot.pending'
        self.log = base / 'var/log/phx-power-tune.log'
        self.conf = base / 'Library/Preferences' / (LABEL + '.conf')
        for path in (self.off, self.mark, self.log, self.conf):
            path.parent.mkdir(parents=True, exist_ok=True)
        self.writes = self.fake / 'writes'
        self.reads = self.fake / 'reads'

    def run(self, polls, conf=None, args=('--watch',), watch_max=None):
        base_sysctl = dict(BASE)
        for key, value in (polls[0].get('sysctl') or {}).items():
            if value is None:
                base_sysctl.pop(key, None)
            else:
                base_sysctl[key] = str(value)
        state = {
            'sysctl': base_sysctl,
            'power': polls[0].get('power', 'ac'),
            'poll': 0,
            'now': 1000,
        }
        (self.fake / 'sysctl').write_text(
            ''.join(k + '=' + v + '\n' for k, v in state['sysctl'].items()))
        (self.fake / 'power').write_text(state['power'] + '\n')
        (self.fake / 'poll').write_text('0\n')
        (self.fake / 'now').write_text('1000\n')
        lines = []
        running_power = polls[0].get('power', 'ac')
        for idx, poll in enumerate(polls):
            running_power = poll.get('power', running_power)
            overrides = ';'.join(
                '%s=%s' % (k, '' if v is None else str(v))
                for k, v in (poll.get('sysctl') or {}).items())
            flags = 'touch_off' if poll.get('touch_off') else ''
            lines.append('%d|%s|%s|%s\n' % (idx, running_power, overrides, flags))
        (self.fake / 'scenario').write_text(''.join(lines))
        if polls[0].get('ioreg_empty'):
            (self.fake / 'ioreg_empty').write_text('1\n')
        else:
            (self.fake / 'ioreg_empty').unlink(missing_ok=True)
        self.writes.write_text('')
        self.reads.write_text('')
        self.log.unlink(missing_ok=True)
        self.off.unlink(missing_ok=True)
        self.conf.unlink(missing_ok=True)
        if conf is not None:
            self.conf.write_text(conf)
        max_polls = watch_max if watch_max is not None else len(polls)
        env = dict(os.environ, FAKE=str(self.fake), FAKE_UID='0', FAKE_POLL_S='3',
                   FAKE_OFF=str(self.off), PHX_TUNE_CONF=str(self.conf),
                   PHX_TUNE_OFF=str(self.off), PHX_TUNE_MARK=str(self.mark),
                   PHX_TUNE_LOG=str(self.log), PHX_TUNE_GUARD_S='0', PHX_TUNE_WAIT_MAX='2',
                   PHX_TUNE_WATCH_MAX_POLLS=str(max_polls),
                   PATH=str(self.bin) + ':/usr/bin:/bin')
        result = subprocess.run(['bash', str(KIT / 'phx-power-tune.sh')] + list(args), env=env,
                                capture_output=True, text=True, timeout=30)
        writes = self.writes.read_text().splitlines()
        log = self.log.read_text() if self.log.exists() else ''
        return result, writes, log


def watch_writes(writes):
    """Watch-mode writes after the boot-time one-shot apply (DEFAULT_WRITES)."""
    return writes[len(BOOT_WRITES):] if writes[:len(BOOT_WRITES)] == BOOT_WRITES else writes


class PmfWatchTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.h = Harness(Path(self._tmp.name))

    def tearDown(self):
        self._tmp.cleanup()

    def test_healthy_ac_is_strictly_zero_write_and_ignores_edc_gfx_bit(self):
        polls = [{'power': 'ac', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '50',
                                             'debug.phx_pm_throttler': '4096'}}] * 4
        result, writes, log = self.h.run(polls)
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(result.stderr, '')
        self.assertEqual(watch_writes(writes), [])
        self.assertIn('watch: started', log)
        self.assertIn('watch: max polls (4) reached; exiting', log)
        self.assertNotIn('EC anomaly', log)
        self.assertNotIn('debug.phx_pmf_dytc_reassert=1', writes)
        self.assertNotIn('debug.phx_pmf_alib_mw=', '\n'.join(writes))

    def test_single_glitch_sample_is_debounced(self):
        polls = [
            {'power': 'ac', 'sysctl': {'debug.phx_pm_socket_mw': '45000'}},
            {'power': 'ac', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '15',
                                       'debug.phx_pm_throttler': '1',
                                       'debug.phx_pm_socket_mw': '45000'}},
            {'power': 'ac', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '50',
                                       'debug.phx_pm_throttler': '0',
                                       'debug.phx_pm_socket_mw': '45000'}},
            {'power': 'ac'},
        ]
        result, writes, log = self.h.run(polls)
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(watch_writes(writes), [])
        self.assertNotIn('EC anomaly', log)

    def test_ec_drop_to_15w_triggers_dytc_reassert_and_alib_45w(self):
        polls = [
            {'power': 'ac', 'sysctl': {'debug.phx_pm_socket_mw': '45000'}},
            {'power': 'ac', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '15',
                                       'debug.phx_pm_throttler': '1',
                                       'debug.phx_pm_socket_mw': '45000'}},
            {'power': 'ac'},
        ]
        result, writes, log = self.h.run(polls)
        self.assertEqual(result.returncode, 0, log)
        ww = watch_writes(writes)
        self.assertIn('debug.phx_pmf_dytc_reassert=1', ww)
        self.assertIn('debug.phx_pmf_alib_mw=45000', ww)
        self.assertLess(ww.index('debug.phx_pmf_dytc_reassert=1'),
                        ww.index('debug.phx_pmf_alib_mw=45000'))
        self.assertIn('EC anomaly confirmed stapm_cur=15 throttler=1', log)
        self.assertNotIn('dytc_status', log)
        self.assertNotIn('debug.phx_pmf_dytc_status', self.h.reads.read_text().splitlines())
        self.assertIn('PMF DYTC DUAP reassert triggered', log)
        self.assertIn('PMF ALIB(0x0C) equalized limit -> 45000mW', log)

    def test_thermal_ceiling_78c_strictly_suppresses_all_writes(self):
        for label, override in [
            ('smc exact ceiling', {'debug.phx_smc_temp_mc': '78000'}),
            ('smc above ceiling', {'debug.phx_smc_temp_mc': '85000'}),
            ('soc centi-C ceiling', {'debug.phx_pm_soc_temp': '7800'}),
            ('gfx centi-C ceiling', {'debug.phx_pm_gfx_temp': '7800'}),
        ]:
            with self.subTest(case=label):
                sysctl = {'debug.phx_pm_stapm_cur_mw': '15', 'debug.phx_pm_throttler': '1',
                          'debug.phx_pm_socket_mw': '45000'}
                sysctl.update(override)
                polls = [{'power': 'ac', 'sysctl': sysctl}] * 4
                result, writes, log = self.h.run(polls)
                self.assertEqual(result.returncode, 0, log)
                self.assertEqual(watch_writes(writes), [])
                self.assertIn('thermal guard active', log)
                self.assertNotIn('EC anomaly confirmed', log)

    def test_just_below_thermal_ceiling_still_heals(self):
        polls = [{'power': 'ac', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '15',
                                             'debug.phx_pm_throttler': '1',
                                             'debug.phx_pm_socket_mw': '45000',
                                             'debug.phx_smc_temp_mc': '77999'}}] * 3
        result, writes, log = self.h.run(polls)
        self.assertEqual(result.returncode, 0, log)
        ww = watch_writes(writes)
        self.assertIn('debug.phx_pmf_dytc_reassert=1', ww)
        self.assertIn('debug.phx_pmf_alib_mw=45000', ww)

    def test_missing_thermal_sensor_fails_closed(self):
        polls = [{'power': 'ac', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '15',
                                             'debug.phx_pm_throttler': '1',
                                             'debug.phx_pm_socket_mw': '45000',
                                             'debug.phx_smc_temp_mc': None,
                                             'debug.phx_pm_soc_temp': None,
                                             'debug.phx_pm_gfx_temp': None}}] * 3
        result, writes, log = self.h.run(polls)
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(watch_writes(writes), [])
        self.assertIn('thermal sensors unavailable', log)

    def test_fake_watts_60_on_ac_does_not_limit_ac_power(self):
        # ioreg reports AdapterDetails.Watts=60 (SMCBatteryManager default) with ExternalConnected=Yes.
        polls = [{'power': 'ac', 'sysctl': {'debug.phx_pm_socket_mw': '45000'}},
                 {'power': 'ac', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '15',
                                            'debug.phx_pm_throttler': '1',
                                            'debug.phx_pm_socket_mw': '45000'}},
                 {'power': 'ac'}]
        result, writes, log = self.h.run(polls)
        self.assertEqual(result.returncode, 0, log)
        ww = watch_writes(writes)
        self.assertIn('debug.phx_pmf_alib_mw=45000', ww)
        self.assertNotIn('debug.phx_pmf_alib_mw=32000', ww)
        self.assertNotIn('debug.phx_pmf_alib_mw=36000', ww)

    def test_ac_limit_can_be_explicitly_overridden_for_a_real_60w_adapter(self):
        polls = [{'power': 'ac', 'sysctl': {'debug.phx_pm_socket_mw': '45000'}},
                 {'power': 'ac', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '15',
                                            'debug.phx_pm_throttler': '1',
                                            'debug.phx_pm_socket_mw': '45000'}},
                 {'power': 'ac'}]
        result, writes, log = self.h.run(polls, conf='PMF_AC_LIMIT_MW=32000\n')
        self.assertEqual(result.returncode, 0, log)
        ww = watch_writes(writes)
        self.assertIn('debug.phx_pmf_alib_mw=32000', ww)
        self.assertNotIn('debug.phx_pmf_alib_mw=45000', ww)

    def test_ac_battery_transitions_apply_and_restore_profiles(self):
        polls = [
            {'power': 'ac', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '50'}},
            {'power': 'batt', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '25',
                                         'debug.phx_pm_throttler': '0'}},
            {'power': 'batt', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '25'}},
            {'power': 'ac', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '50'}},
        ]
        result, writes, log = self.h.run(polls)
        self.assertEqual(result.returncode, 0, log)
        ww = watch_writes(writes)
        self.assertEqual(ww, [
            'debug.phx_cppc_max=135',
            'debug.phx_pmf_alib_mw=25000',
            'debug.phx_cppc_max=160',
            'debug.phx_pmf_alib_mw=45000',
        ])
        self.assertIn('power=battery (AC->battery)', log)
        self.assertIn('power=AC (battery->AC)', log)
        # Battery STAPM=25 W is expected and never triggers an AC self-heal.
        self.assertNotIn('EC anomaly', log)

    def test_pmset_fallback_when_ioreg_has_no_external_connected(self):
        polls = [
            {'power': 'ac', 'ioreg_empty': True},
            {'power': 'batt', 'ioreg_empty': True},
        ]
        result, writes, log = self.h.run(polls)
        self.assertEqual(result.returncode, 0, log)
        self.assertIn('power=battery (AC->battery)', log)

    def test_three_heals_below_25w_enter_backoff_with_cppc_130_then_recover(self):
        polls = [{'power': 'ac', 'sysctl': {'debug.phx_pm_socket_mw': '45000'}}]
        polls += [{'power': 'ac', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '20',
                                             'debug.phx_pm_throttler': '1',
                                             'debug.phx_pm_socket_mw': '45000'}}] * 10
        polls += [{'power': 'ac', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '42',
                                             'debug.phx_pm_throttler': '0',
                                             'debug.phx_pm_socket_mw': '45000'}}] * 2
        result, writes, log = self.h.run(polls, conf='PMF_HEAL_COOLDOWN_S=10\n')
        self.assertEqual(result.returncode, 0, log)
        ww = watch_writes(writes)
        self.assertGreaterEqual(ww.count('debug.phx_pmf_dytc_reassert=1'), 3)
        self.assertIn('debug.phx_cppc_max=130', ww)
        self.assertIn('debug.phx_cppc_max=160', ww)
        self.assertLess(ww.index('debug.phx_cppc_max=130'), ww.index('debug.phx_cppc_max=160'))
        self.assertIn('entering backoff and setting CPPC max 130', log)
        self.assertIn('recovered stapm_cur=42W >= 40W; restoring CPPC max 160', log)

    def test_degraded_mode_without_kernel_pmf_sysctls_logs_and_shaves_cppc(self):
        polls = [{'power': 'ac', 'sysctl': {'debug.phx_pmf_supported': None,
                                            'debug.phx_pm_stapm_cur_mw': '20',
                                            'debug.phx_pm_throttler': '1',
                                            'debug.phx_pm_socket_mw': '45000'}}] * 10
        result, writes, log = self.h.run(polls, conf='PMF_HEAL_COOLDOWN_S=10\n')
        self.assertEqual(result.returncode, 0, log)
        ww = watch_writes(writes)
        self.assertFalse(any(w.startswith('debug.phx_pmf_') for w in ww), ww)
        self.assertIn('debug.phx_cppc_max=130', ww)
        self.assertIn('graceful degradation: log + CPPC peak shaving only', log)

    def test_pmf_watch_zero_disables_watch_loop(self):
        polls = [{'power': 'ac', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '15',
                                            'debug.phx_pm_throttler': '1'}}] * 3
        result, writes, log = self.h.run(polls, conf='PMF_WATCH=0\n')
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(watch_writes(writes), [])
        self.assertIn('watch: disabled by PMF_WATCH=0', log)
        self.assertNotIn('watch: started', log)

    def test_kill_switch_during_watch_exits_cleanly_without_writes(self):
        polls = [
            {'power': 'ac'},
            {'power': 'ac', 'touch_off': True},
            {'power': 'ac', 'sysctl': {'debug.phx_pm_stapm_cur_mw': '15',
                                       'debug.phx_pm_throttler': '1'}},
        ]
        result, writes, log = self.h.run(polls, watch_max=5)
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(watch_writes(writes), [])
        self.assertIn('watch: kill switch present', log)

    def test_pm_gfx_min_is_recognized_without_unknown_key_warning(self):
        # Nonzero floor is validated and applied; 0 leaves the default untouched.
        result, writes, log = self.h.run([{'power': 'ac'}], conf='PM_GFX_MIN=1200\n',
                                         args=(), watch_max=0)
        self.assertEqual(result.returncode, 0, log)
        self.assertNotIn('unknown config key PM_GFX_MIN', log)
        self.assertIn('debug.phx_pm_gfx_min=1200', writes)

        result, writes, log = self.h.run([{'power': 'ac'}], conf='PM_GFX_MIN=0\n',
                                         args=(), watch_max=0)
        self.assertEqual(result.returncode, 0, log)
        self.assertNotIn('unknown config key PM_GFX_MIN', log)
        self.assertFalse(any(w.startswith('debug.phx_pm_gfx_min=') for w in writes))

        result, writes, log = self.h.run([{'power': 'ac'}],
                                         conf='PM_GFX_MIN=1200\nPM_GFX_MAX=800\n',
                                         args=(), watch_max=0)
        self.assertEqual(result.returncode, 0, log)
        self.assertIn('WARN: PM_GFX_MIN=1200 exceeds PM_GFX_MAX=800; keeping 0', log)
        self.assertFalse(any(w.startswith('debug.phx_pm_gfx_min=') for w in writes))

    def test_shipped_config_produces_no_unknown_key_warning(self):
        result, writes, log = self.h.run(
            [{'power': 'ac'}], conf=(KIT / (LABEL + '.conf')).read_text(), args=(), watch_max=0)
        self.assertEqual(result.returncode, 0, log)
        self.assertNotIn('unknown config key', log)
        self.assertEqual(writes, BOOT_WRITES)

    def test_opt_in_without_watch_flag_remains_one_shot(self):
        result, writes, log = self.h.run([{'power': 'ac'}], args=(), watch_max=0)
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(writes, BOOT_WRITES)
        self.assertNotIn('watch: started', log)
        self.assertTrue(log.rstrip().endswith('] done'))

    # ---- Item 248: load-gated, debounced, non-intrusive watch ----

    def test_idle_low_stapm_is_load_gated_with_zero_heals_strikes_backoff_or_dytc_reads(self):
        idle = {'debug.phx_pm_socket_mw': '8000', 'debug.phx_pm_stapm_cur_mw': '10',
                'debug.phx_pm_throttler': '1'}
        polls = [{'power': 'ac', 'sysctl': dict(idle)} for _ in range(20)]
        result, writes, log = self.h.run(polls)
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(watch_writes(writes), [])
        self.assertNotIn('EC anomaly confirmed', log)
        self.assertNotIn('entering backoff', log)
        self.assertNotIn('recovered', log)
        # Low-noise: the idle suppression is logged once, not once per poll.
        self.assertEqual(log.count('low STAPM at idle ignored'), 1)
        self.assertIn('load_min=25000mW', log)
        self.assertIn('cooldown=30s', log)
        reads = self.h.reads.read_text().splitlines()
        self.assertNotIn('debug.phx_pmf_dytc_status', reads)

    def test_loaded_single_sample_dip_is_debounced_by_streak(self):
        healthy = {'debug.phx_pm_socket_mw': '45000', 'debug.phx_pm_stapm_cur_mw': '50',
                   'debug.phx_pm_throttler': '0'}
        dip = {'debug.phx_pm_socket_mw': '45000', 'debug.phx_pm_stapm_cur_mw': '20',
               'debug.phx_pm_throttler': '1'}
        polls = [
            {'power': 'ac', 'sysctl': dict(healthy)},
            {'power': 'ac', 'sysctl': dict(dip)},
            {'power': 'ac', 'sysctl': dict(healthy)},
            {'power': 'ac', 'sysctl': dict(healthy)},
        ]
        result, writes, log = self.h.run(polls)
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(watch_writes(writes), [])
        self.assertNotIn('EC anomaly confirmed', log)

        # A two-sample loaded dip is still below PMF_ANOMALY_STREAK=3.
        polls = [
            {'power': 'ac', 'sysctl': dict(healthy)},
            {'power': 'ac', 'sysctl': dict(dip)},
            {'power': 'ac', 'sysctl': dict(dip)},
            {'power': 'ac', 'sysctl': dict(healthy)},
        ]
        result, writes, log = self.h.run(polls, conf='PMF_ANOMALY_STREAK=3\n')
        self.assertEqual(result.returncode, 0, log)
        self.assertEqual(watch_writes(writes), [])
        self.assertNotIn('EC anomaly confirmed', log)

    def test_sustained_loaded_dip_heals_once_then_respects_cooldown(self):
        loaded = {'debug.phx_pm_socket_mw': '45000', 'debug.phx_pm_stapm_cur_mw': '20',
                  'debug.phx_pm_throttler': '1'}
        polls = [{'power': 'ac', 'sysctl': dict(loaded)} for _ in range(10)]
        result, writes, log = self.h.run(polls)
        self.assertEqual(result.returncode, 0, log)
        ww = watch_writes(writes)
        self.assertEqual(ww.count('debug.phx_pmf_dytc_reassert=1'), 1)
        self.assertEqual(ww.count('debug.phx_pmf_alib_mw=45000'), 1)
        self.assertLess(ww.index('debug.phx_pmf_dytc_reassert=1'),
                        ww.index('debug.phx_pmf_alib_mw=45000'))
        self.assertEqual(log.count('EC anomaly confirmed'), 1)
        self.assertNotIn('debug.phx_cppc_max=130', ww)
        self.assertNotIn('debug.phx_pmf_dytc_status', self.h.reads.read_text().splitlines())

    def test_persistent_loaded_failure_backs_off_then_recovers_when_stable(self):
        loaded = {'debug.phx_pm_socket_mw': '45000', 'debug.phx_pm_stapm_cur_mw': '20',
                  'debug.phx_pm_throttler': '1'}
        stable = {'debug.phx_pm_socket_mw': '45000', 'debug.phx_pm_stapm_cur_mw': '45',
                  'debug.phx_pm_throttler': '0'}
        polls = [{'power': 'ac', 'sysctl': dict(loaded)} for _ in range(10)]
        polls += [{'power': 'ac', 'sysctl': dict(stable)} for _ in range(2)]
        result, writes, log = self.h.run(polls, conf='PMF_HEAL_COOLDOWN_S=10\n')
        self.assertEqual(result.returncode, 0, log)
        ww = watch_writes(writes)
        self.assertGreaterEqual(ww.count('debug.phx_pmf_dytc_reassert=1'), 3)
        self.assertIn('debug.phx_cppc_max=130', ww)
        self.assertIn('debug.phx_cppc_max=160', ww)
        self.assertLess(ww.index('debug.phx_cppc_max=130'), ww.index('debug.phx_cppc_max=160'))
        self.assertIn('entering backoff and setting CPPC max 130', log)
        self.assertIn('recovered stapm_cur=45W >= 40W; restoring CPPC max 160', log)
        self.assertNotIn('debug.phx_pmf_dytc_status', self.h.reads.read_text().splitlines())

    def test_backoff_recovers_after_idle_cooldown(self):
        loaded = {'debug.phx_pm_socket_mw': '45000', 'debug.phx_pm_stapm_cur_mw': '20',
                  'debug.phx_pm_throttler': '1'}
        idle = {'debug.phx_pm_socket_mw': '8000', 'debug.phx_pm_stapm_cur_mw': '10',
                'debug.phx_pm_throttler': '1'}
        polls = [{'power': 'ac', 'sysctl': dict(loaded)} for _ in range(5)]
        polls += [{'power': 'ac', 'sysctl': dict(idle)} for _ in range(3)]
        conf = ('PMF_ANOMALY_STREAK=1\nPMF_HEAL_COOLDOWN_S=1\nPMF_BACKOFF_S=5\n'
                'PMF_WRITE_GAP_S=0\n')
        result, writes, log = self.h.run(polls, conf=conf)
        self.assertEqual(result.returncode, 0, log)
        ww = watch_writes(writes)
        self.assertIn('debug.phx_cppc_max=130', ww)
        self.assertIn('debug.phx_cppc_max=160', ww)
        self.assertLess(ww.index('debug.phx_cppc_max=130'), ww.index('debug.phx_cppc_max=160'))
        self.assertIn('entering backoff and setting CPPC max 130', log)
        self.assertIn('recovered idle for', log)
        self.assertIn('restoring CPPC max 160 and leaving backoff', log)

    def test_existing_legacy_conf_without_new_keys_parses_with_safe_defaults(self):
        legacy_conf = '\n'.join([
            'PM_CG=1', 'PM_MODE=1', 'PM_GFX_MIN=0', 'PM_GFX_MAX=0', 'CPPC_ENABLE=1',
            'CPPC_BOOST=1', 'CPPC_MIN=-2', 'CPPC_MAX=-2', 'CPPC_EPP=128', 'PHX_SDMA_UNHALT=0',
            'PHX_GFXOFF=0', 'PMF_WATCH=1', 'PMF_POLL_S=3', 'PMF_STAPM_FLOOR_W=35',
            'PMF_THERM_CEIL_C=78', 'PMF_AC_LIMIT_MW=45000', 'PMF_BATT_LIMIT_MW=25000',
            'CPPC_BATT_MAX=135', 'PMF_FALLBACK_CPPC_MAX=130', 'PMF_HEAL_INTERVAL_S=10',
            'PMF_BACKOFF_S=60', 'PMF_WRITE_GAP_S=2', 'PMF_RECOVER_W=40', 'PMF_BACKOFF_W=25',
            'PMF_CONFIRM_SAMPLES=2']) + '\n'
        idle = {'debug.phx_pm_socket_mw': '8000', 'debug.phx_pm_stapm_cur_mw': '10',
                'debug.phx_pm_throttler': '1'}
        polls = [{'power': 'ac', 'sysctl': dict(idle)} for _ in range(5)]
        result, writes, log = self.h.run(polls, conf=legacy_conf)
        self.assertEqual(result.returncode, 0, log)
        self.assertNotIn('unknown config key', log)
        self.assertNotIn('WARN:', log)
        # New keys fall back to their safe defaults; the legacy 10 s heal interval cannot
        # lower the 30 s cooldown floor.
        self.assertIn('load_min=25000mW', log)
        self.assertIn('backoff_cppc=130', log)
        self.assertIn('streak=2', log)
        self.assertIn('cooldown=30s', log)
        self.assertEqual(watch_writes(writes), [])

    def test_legacy_alias_keys_still_map_to_the_new_knobs(self):
        conf = 'PMF_HEAL_INTERVAL_S=120\nPMF_FALLBACK_CPPC_MAX=120\nPMF_CONFIRM_SAMPLES=3\n'
        result, writes, log = self.h.run([{'power': 'ac'}], conf=conf, watch_max=1)
        self.assertEqual(result.returncode, 0, log)
        self.assertNotIn('unknown config key', log)
        self.assertIn('cooldown=120s', log)
        self.assertIn('backoff_cppc=120', log)
        self.assertIn('streak=3', log)

    def test_load_gate_zero_restores_legacy_idle_healing(self):
        idle = {'debug.phx_pm_socket_mw': '8000', 'debug.phx_pm_stapm_cur_mw': '10',
                'debug.phx_pm_throttler': '1'}
        polls = [{'power': 'ac', 'sysctl': dict(idle)} for _ in range(3)]
        result, writes, log = self.h.run(polls, conf='PMF_LOAD_MIN_MW=0\n')
        self.assertEqual(result.returncode, 0, log)
        ww = watch_writes(writes)
        self.assertIn('debug.phx_pmf_dytc_reassert=1', ww)
        self.assertIn('debug.phx_pmf_alib_mw=45000', ww)
        self.assertNotIn('debug.phx_pmf_dytc_status', self.h.reads.read_text().splitlines())


if __name__ == '__main__':
    unittest.main(verbosity=2)
