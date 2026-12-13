# SPDX-License-Identifier: GPL-3.0-or-later
# Run: python3 -B -m unittest discover -s tests/qualification -v
"""v3 (signed A/V, moving-map) packages are accepted; v2 history keeps its contract (#137)."""
from __future__ import annotations

import unittest

from fixture import PackageTest, make_package, rebind, write
from common import EvidenceError, load
from check_wired import check


class V3PackageTests(PackageTest):
    def setUp(self) -> None:
        super().setUp()
        self.manifest = make_package(self.root, version=3)
        # Building a package is slow; tampering cases restore these bytes instead.
        self.pristine = {name: (self.root / name).read_bytes()
                         for name in ('perf.json', 'soak.json', 'wired.json')}

    def restore(self) -> None:
        for name, data in self.pristine.items():
            (self.root / name).write_bytes(data)

    def tamper(self, field: str, change) -> None:
        name = 'perf.json' if field == 'perf_30m' else 'soak.json'
        doc = load(self.root / name).values
        change(doc)
        write(self.root / name, doc)
        rebind(self.manifest, field)

    def test_v3_package_passes(self) -> None:
        for name in ('perf.json', 'soak.json'):
            self.assertEqual(load(self.root / name).text('schema'), 'aa-projection-perf/3')
        check(self.manifest)
        self.assertEqual(self.cli('check_wired.py').returncode, 0)

    def test_a_wireless_result_never_counts_as_wired_qualification(self) -> None:
        # PR #158 review P1-1: a schema-valid wireless v3 PASS in place of a wired stage.
        snapshot = {'usb_functions': ['mtp', 'adb'], 'usb_aoa': False, 'bluetooth_on': True,
                    'wifi': {'connected': True, 'frequency_mhz': 5180, 'channel': 36, 'rssi_dbm': -48}}
        host = {'readable': True, 'phone_attached': True, 'aoa_attached': False}
        host_during = [{'t_s': float(t), **host} for t in range(0, 7201, 30)]
        power = {'usb_powered': True, 'level': 85, 'status': 2, 'temperature_c': 29.5}
        link = {'phone_usb_cabled': True, 'adb_bound': True, 'adb_bound_after': True,
                'before': snapshot, 'after': snapshot,
                'phone_power': {'before': power, 'after': power},
                'host_usb': {'before': host, 'during': host_during, 'after': host,
                             'window_start_s': 1.0, 'window_end_s': 7201.0}}
        for field in ('perf_30m', 'soak_2h'):
            with self.subTest(field=field):
                self.restore()
                self.tamper(field, lambda d: d.update(mode='wireless', link=link,
                                                      ap_interface='wlan0', ap_channel=36,
                                                      startup_basis='harness_launch_to_active'))
                with self.assertRaises(EvidenceError) as raised:
                    check(self.manifest)
                self.assertEqual(str(raised.exception), 'INVALID_FIELD:mode')

    def test_both_results_without_stimulus_are_rejected(self) -> None:
        # The review's reproduction: both stages disclose that no stimulus ran.
        for field in ('perf_30m', 'soak_2h'):
            self.tamper(field, lambda d: d['workload'].update(drags=0, stimulus_started=False))
        with self.assertRaises(EvidenceError):
            check(self.manifest)

    def test_v3_contract_fields_must_agree_and_pass(self) -> None:
        cases = {
            'p99 metric differs from the contract block':
                lambda d: d['metrics']['av_p99_abs_ms'].update(value=11.0),
            'contract not passed': lambda d: d['av_contract'].update(passed=False),
            'a clause failed': lambda d: d['av_contract']['clauses'].update(coverage=False),
            'coverage below the floor': lambda d: d['metrics']['av_coverage_pct'].update(value=80.0),
            'coverage floor weakened': lambda d: d['metrics']['av_coverage_pct'].update(budget_min=50.0),
            'static workload': lambda d: d['workload'].update(kind='none'),
            'stimulus never ran (review repro)':
                lambda d: d['workload'].update(drags=0, stimulus_started=False),
            'stimulus started, too few drags':
                lambda d: d['workload'].update(drags=int(0.25 * d['run_status']['active_projection_seconds']) - 1),
            'av_sync_ms gated again': lambda d: d['metrics']['av_sync_ms'].update(gated=True),
            'excursions over the allowance': lambda d: (
                d['metrics']['av_excursions'].update(value=d['metrics']['av_excursions']['budget_max'] + 1),
                d['av_contract'].update(excursions=d['av_contract']['excursion_allowance'] + 1)),
            'excursion allowance raised': lambda d: (
                d['metrics']['av_excursions'].update(budget_max=99),
                d['av_contract'].update(excursion_allowance=99)),
            'a pair over the hard cap': lambda d: (
                d['metrics']['av_hard_cap_pairs'].update(value=1),
                d['av_contract'].update(over_hard_cap=1)),
            'hard cap limit loosened': lambda d: d['av_contract']['limits'].update(hard_cap_ms=200.0),
            'excursion clause failed': lambda d: d['av_contract']['clauses'].update(excursions=False),
            'cap variant instead of the soak rate': lambda d: d['av_contract'].update(max_clause='cap'),
            'max |skew| gated again': lambda d: d['metrics']['av_max_abs_ms'].update(gated=True),
            'player not shown stopped': lambda d: d['workload'].update(
                cleanup_failures=['media_stop_unverified: org.example.player after 3 attempts']),
            'a phone command failed': lambda d: d['workload'].update(phone_failure='media: exit 1'),
            'phone failure not recorded': lambda d: d['workload'].pop('phone_failure'),
            'drags stopped mid-stage': lambda d: d['workload'].update(max_drag_gap_s=600.0),
            'drag gap just over the limit': lambda d: d['workload'].update(max_drag_gap_s=10.01),
            'no drag continuity evidence': lambda d: d['workload'].update(max_drag_gap_s=None),
            'build during the stage': lambda d: d['run_status'].update(
                concurrent_builds=[{'t_s': 600.0, 'processes': ['4242 cc1plus']}]),
            'no build watch': lambda d: d['run_status'].update(concurrent_builds=None),
            'build watch dropped': lambda d: d['run_status'].pop('concurrent_builds'),
            'display exit 3': lambda d: d['run_status'].update(display_exit_code=3),
            'display exit -15': lambda d: d['run_status'].update(display_exit_code=-15),
            'display exit null': lambda d: d['run_status'].update(display_exit_code=None),
            'display exit absent': lambda d: d['run_status'].pop('display_exit_code'),
        }
        for label, change in cases.items():
            for field in ('perf_30m', 'soak_2h'):
                with self.subTest(case=label, field=field):
                    self.restore()
                    self.tamper(field, change)
                    with self.assertRaises(EvidenceError):
                        check(self.manifest)


class V4PackageTests(PackageTest):
    def test_v4_requires_consistent_same_content_evidence(self) -> None:
        manifest = make_package(self.root, version=4)
        check(manifest)
        path = self.root / 'perf.json'
        pristine = path.read_bytes()
        cases = (
            (('av_same_content', 'passed'), None, 'INVALID_FIELD:passed'),
            (('av_same_content', 'window_coverage'), 0.7, 'PERF_AV_SAME_CONTENT_COVERAGE'),
            (('av_same_content', 'judged_windows'), 0, 'PERF_AV_SAME_CONTENT_COVERAGE'),
            (('av_same_content', 'estimate_max_ms'), 80, 'PERF_BUDGET:av_same_content'),
            (('budgets', 'av_same_content_abs_ms_max'), 80, 'PERF_SCHEMA'),
        )
        for (block, key), value, reason in cases:
            with self.subTest(key=key):
                path.write_bytes(pristine)
                doc = load(path).values
                doc[block][key] = value
                write(path, doc)
                rebind(manifest, 'perf_30m')
                with self.assertRaisesRegex(EvidenceError, reason):
                    check(manifest)


class V2HistoryTests(PackageTest):
    def test_v2_package_still_passes_under_its_own_contract(self) -> None:
        self.assertEqual(load(self.root / 'soak.json').text('schema'), 'aa-projection-perf/2')
        check(self.manifest)

    def test_v2_av_sync_budget_still_gates_v2(self) -> None:
        doc = load(self.root / 'soak.json').values
        doc['metrics']['av_sync_ms']['value'] = 50.5
        write(self.root / 'soak.json', doc)
        rebind(self.manifest, 'soak_2h')
        with self.assertRaises(EvidenceError):
            check(self.manifest)

    def test_v2_live_stage_rejects_missing_or_nonzero_display_exit_code(self) -> None:
        for field, filename in (('perf_30m', 'perf.json'), ('soak_2h', 'soak.json')):
            for label, mutate in (
                ('exit_3', lambda d: d['run_status'].update(display_exit_code=3)),
                ('exit_neg15', lambda d: d['run_status'].update(display_exit_code=-15)),
                ('null', lambda d: d['run_status'].update(display_exit_code=None)),
                ('absent', lambda d: d['run_status'].pop('display_exit_code')),
            ):
                with self.subTest(field=field, case=label):
                    manifest = make_package(self.root, version=2)
                    path = self.root / filename
                    doc = load(path).values
                    mutate(doc)
                    write(path, doc)
                    rebind(manifest, field)
                    with self.assertRaises(EvidenceError):
                        check(manifest)


if __name__ == '__main__':
    unittest.main()
