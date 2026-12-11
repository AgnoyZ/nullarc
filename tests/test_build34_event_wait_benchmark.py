#!/usr/bin/env python3
"""Offline tests: the event-wait harness validates evidence and never fabricates it."""
import copy
import importlib.util
import json
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location(
    'event_wait_benchmark', ROOT / 'tools/build34_event_wait_benchmark.py')
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)


def sample(order, pair, role, latency, cpu, *, temp=50.0, gfx=800, soc=1200, idle=None):
    run = {
        'order': order,
        'pair': pair,
        'role': role,
        'cpu_time_ns': cpu,
        'latency_ns': list(latency),
        'correctness': {
            'verified': True,
            'mismatches': 0,
            'checks': {'frames_decoded': True, 'mismatched_bytes': 0},
        },
        'thermal_clock': {
            'package_temp_c': temp,
            'gfx_clock_mhz': gfx,
            'soc_clock_mhz': soc,
        },
    }
    if idle is not None:
        run['idle_power'] = idle
    return run


def default_samples():
    return [
        sample(0, 0, 'control', [100, 200, 300, 400], 1000),
        sample(1, 0, 'candidate', [150, 250, 350, 450], 1100),
        sample(2, 1, 'candidate', [150, 250, 350, 450], 1100),
        sample(3, 1, 'control', [100, 200, 300, 400], 1000),
    ]


def manifest(samples=None):
    return {
        'schema': m.SCHEMA,
        'workload': {
            'id': 'phx-event-wait-submit-complete',
            'binary_sha256': 'a' * 64,
            'source_commit': 'b' * 40,
            'driver': {
                'PhxBringup_build': 34,
                'PhxBringup_sha256': 'c' * 64,
                'PhxAccel_sha256': 'd' * 64,
                'sysctl': {'debug.phx_gpu_ts': 1, 'debug.phx_uma_vram': 2},
            },
            'parameters': {'iterations': 1000, 'warmup': 100, 'submissions': 8},
        },
        'measurement': {
            'latency_unit': 'ns',
            'cpu_time_unit': 'ns',
            'idle_power': {'measured': False, 'source': 'none', 'unit': 'mW'},
            'thermal_clock': {
                'source': 'powermetrics',
                'temperature_unit': 'celsius',
                'clock_unit': 'MHz',
            },
        },
        'pairing': {
            'scheme': 'alternating',
            'seed': 20261209,
            'control': 'baseline-poll',
            'candidate': 'completion-hint',
        },
        'samples': default_samples() if samples is None else samples,
    }


class SummaryTests(unittest.TestCase):
    def test_reports_p50_p95_units_and_offline_status(self):
        result = m.summarize(manifest())
        latency = result['submit_to_completion']
        self.assertEqual(latency['unit'], 'ns')
        self.assertEqual(latency['control']['p50'], 200)
        self.assertEqual(latency['control']['p95'], 400)
        self.assertEqual(latency['candidate']['p50'], 250)
        self.assertEqual(latency['candidate']['p95'], 450)
        self.assertEqual(latency['paired_delta_p50']['count'], 2)
        self.assertEqual(latency['paired_delta_p50']['p50'], 50)
        self.assertEqual(result['cpu_time']['paired_delta']['p50'], 100)
        self.assertTrue(result['methodology']['offline_harness'])
        self.assertFalse(result['methodology']['executed_workload'])
        self.assertFalse(result['methodology']['measured_power'])
        self.assertEqual(result['correctness']['total_mismatches'], 0)
        self.assertEqual(result['correctness']['checks_executed'], 8)
        self.assertEqual(result['thermal_clock']['source'], 'powermetrics')
        self.assertEqual(result['sample_order'][0]['order'], 0)
        self.assertEqual([run['role'] for run in result['sample_order']],
                         ['control', 'candidate', 'candidate', 'control'])

    def test_raw_manifest_is_preserved_and_output_is_deterministic(self):
        source = manifest()
        before = copy.deepcopy(source)
        first = m.summarize(source)
        second = m.summarize(copy.deepcopy(before))
        self.assertEqual(source, before)
        self.assertEqual(first, second)
        self.assertEqual(first['raw_manifest'], before)
        self.assertEqual(json.loads(json.dumps(first)), first)

    def test_nearest_rank_definition(self):
        runs = [sample(0, 0, 'control', [5, 1, 4, 2, 3], 10),
                sample(1, 0, 'candidate', [10], 20)]
        result = m.summarize(manifest(runs))
        control = result['submit_to_completion']['control']
        self.assertEqual((control['count'], control['p50'], control['p95']), (5, 3, 5))
        candidate = result['submit_to_completion']['candidate']
        self.assertEqual((candidate['count'], candidate['p50'], candidate['p95']), (1, 10, 10))

    def test_measured_idle_power_is_summarized_with_its_units(self):
        source = manifest([sample(0, 0, 'control', [10, 20], 100, idle=3500),
                           sample(1, 0, 'candidate', [10, 20], 100, idle=3400)])
        source['measurement']['idle_power'] = {
            'measured': True, 'source': 'wall-meter', 'unit': 'mW'}
        result = m.summarize(source)
        power = result['idle_power']
        self.assertTrue(power['measured'])
        self.assertEqual(power['source'], 'wall-meter')
        self.assertEqual(power['unit'], 'mW')
        self.assertEqual(power['summary']['count'], 2)
        self.assertEqual(power['summary']['p50'], 3400)

    def test_counterbalanced_first_role_blocks_are_accepted(self):
        runs, order = [], 0
        for pair, first in enumerate(('control', 'control', 'candidate', 'candidate')):
            second = 'candidate' if first == 'control' else 'control'
            runs.append(sample(order, pair, first, [10], 100))
            runs.append(sample(order + 1, pair, second, [10], 100))
            order += 2
        source = manifest(runs)
        source['pairing']['scheme'] = 'counterbalanced'
        self.assertEqual(m.summarize(source)['methodology']['pairs'], 4)


class RejectionTests(unittest.TestCase):
    def assertRejected(self, source, pattern=None):
        with self.assertRaisesRegex(ValueError, pattern) if pattern else self.assertRaises(ValueError):
            m.summarize(source)

    def test_correctness_failures_are_refused(self):
        for mutate in (
            lambda s: s['samples'][0]['correctness'].__setitem__('verified', False),
            lambda s: s['samples'][0]['correctness'].__setitem__('mismatches', 1),
            lambda s: s['samples'][0]['correctness']['checks'].__setitem__('frames_decoded', False),
            lambda s: s['samples'][0]['correctness']['checks'].__setitem__('gpu_faults', 1),
            lambda s: s['samples'][0]['correctness'].__setitem__('checks', {}),
        ):
            source = manifest()
            mutate(source)
            self.assertRejected(source)

    def test_pairing_and_order_violations_are_refused(self):
        def two_controls(source):
            source['samples'][1]['role'] = 'control'

        def non_adjacent(source):
            source['samples'][1]['order'], source['samples'][2]['order'] = 2, 1

        def duplicate_order(source):
            source['samples'][1]['order'] = 0

        for mutate in (two_controls, non_adjacent, duplicate_order):
            source = manifest()
            mutate(source)
            self.assertRejected(source)
        self.assertRejected(manifest([sample(0, 0, 'control', [1], 1)]), 'even number')

    def test_alternating_scheme_rejects_order_bias(self):
        runs, order = [], 0
        for pair in range(4):
            runs.append(sample(order, pair, 'control', [10], 100))
            runs.append(sample(order + 1, pair, 'candidate', [10], 100))
            order += 2
        self.assertRejected(manifest(runs), 'flip every pair')

    def test_workload_identity_must_be_pinned(self):
        for mutate in (
            lambda s: s['workload'].__setitem__('binary_sha256', 'a' * 63),
            lambda s: s['workload'].__setitem__('source_commit', 'b' * 39),
            lambda s: s['workload']['parameters'].pop('iterations'),
            lambda s: s['workload']['driver']['sysctl'].clear(),
            lambda s: s['workload'].__setitem__('extra', 1),
        ):
            source = manifest()
            mutate(source)
            self.assertRejected(source)

    def test_measurement_provenance_and_units_are_required(self):
        mutations = (
            lambda s: s['measurement'].__setitem__('latency_unit', 'us'),
            lambda s: s['measurement'].__setitem__('cpu_time_unit', 'ticks'),
            lambda s: s['measurement']['idle_power'].__setitem__('unit', 'Watt'),
            lambda s: s['measurement']['idle_power'].__setitem__('source', 'guess'),
            lambda s: s['measurement']['idle_power'].__setitem__('measured', True),
            lambda s: s['measurement']['thermal_clock'].__setitem__('temperature_unit', 'K'),
            lambda s: s['measurement']['thermal_clock'].__setitem__('clock_unit', 'GHz'),
            lambda s: s['measurement']['thermal_clock'].__setitem__('source', ''),
        )
        for mutate in mutations:
            source = manifest()
            mutate(source)
            self.assertRejected(source)

    def test_thermal_clock_state_cannot_be_omitted(self):
        for mutate in (
            lambda s: s['samples'][0]['thermal_clock'].pop('package_temp_c'),
            lambda s: s['samples'][0]['thermal_clock'].__setitem__('gfx_clock_mhz', -1),
            lambda s: s['samples'][0]['thermal_clock'].__setitem__('soc_clock_mhz', 'fast'),
            lambda s: s['samples'][0].pop('thermal_clock'),
        ):
            source = manifest()
            mutate(source)
            self.assertRejected(source)

    def test_power_values_cannot_contradict_the_declaration(self):
        unmeasured = manifest([sample(0, 0, 'control', [1], 1, idle=100),
                               sample(1, 0, 'candidate', [1], 1)])
        self.assertRejected(unmeasured, 'measured = true')

        measured = manifest()
        measured['measurement']['idle_power'] = {
            'measured': True, 'source': 'wall-meter', 'unit': 'mW'}
        self.assertRejected(measured, 'no sample carries idle_power')

    def test_latency_samples_must_be_positive(self):
        for latency in ([], [0], [-1], ['10']):
            runs = [sample(0, 0, 'control', latency, 1),
                    sample(1, 0, 'candidate', [1], 1)]
            self.assertRejected(manifest(runs))
            source = manifest()
            source['samples'][0]['latency_ns'] = latency
            self.assertRejected(source)


class OfflineGuardTests(unittest.TestCase):
    def test_module_has_no_live_execution_path(self):
        source = (ROOT / 'tools/build34_event_wait_benchmark.py').read_text(encoding='utf-8')
        for forbidden in ('import subprocess', 'import socket', 'import urllib',
                          'import os\n', 'os.system', 'Popen', 'run('):
            self.assertNotIn(forbidden, source)
        self.assertNotIn('IOKit', source)
        self.assertNotIn('ioctl', source)


if __name__ == '__main__':
    unittest.main()