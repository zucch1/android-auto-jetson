# SPDX-License-Identifier: GPL-3.0-or-later
"""Synthetic receipts for the readiness and installed checker tests only."""
from check_installed import JOURNALD_LIMITS, SCHEMA, UNITS, export_binding_digest

BUILD_BINS = {
    'aa-wired-receiver': '2' * 64,
    'aa-wireless-receiver': '3' * 64,
    'aa-dummy-display': '4' * 64,
}
PACKAGED_FILES = {
    'usr/bin/aa-wired-receiver': '5' * 64,
    'usr/bin/aa-wireless-receiver': '6' * 64,
    'usr/bin/aa-dummy-display': '7' * 64,
    'usr/libexec/aa-system-helper': '8' * 64,
}


def make_probe(version, *, rx_sha='6' * 64, helper_sha='8' * 64,
               model='synthetic Jetson', dropin_policy='hu_key_path_only'):
    return {
        'model': model,
        'arch': 'aarch64',
        'version': version,
        'configuration_digest': 'c' * 64,
        'receiver_sha256': rx_sha,
        'receiver_pin_sha256': rx_sha,
        'services': {
            'aa-system-helper.service': {
                'active': 'active',
                'fragment_path': '/usr/lib/systemd/system/aa-system-helper.service',
                'dropin_policy': 'none',
                'need_daemon_reload': 'no',
                'restart': 'on-failure',
                'limit_core': '0',
                'limit_core_soft': '0',
                'main_pid': 101,
                'exe_path': '/usr/libexec/aa-system-helper',
                'exe_sha256': helper_sha,
                'file_sha256': helper_sha,
                'unit_sha256': 'd' * 64,
                'log_seen': True,
            },
            'aa-receiver.service': {
                'active': 'active',
                'fragment_path': '/usr/lib/systemd/user/aa-receiver.service',
                'dropin_policy': dropin_policy,
                'need_daemon_reload': 'no',
                'restart': 'on-failure',
                'limit_core': '0',
                'limit_core_soft': '0',
                'main_pid': 202,
                'exe_path': '/usr/bin/aa-wireless-receiver',
                'exe_sha256': rx_sha,
                'file_sha256': rx_sha,
                'unit_sha256': 'd' * 64,
                'log_seen': True,
            },
        },
        'dbus': {'helper_name_owned': True, 'receiver_introspected': True},
        'journald': {'active': True, 'limits': dict(JOURNALD_LIMITS)},
        'observed_at_utc': '2026-12-27T01:00:00Z',
    }


def make_projection(rx_sha='9' * 64):
    return {
        'owner_pid': 202,
        'owner_exe': '/usr/bin/aa-wireless-receiver',
        'owner_sha256': rx_sha,
        'projection_token': 1,
        'effective_path': 'software',
        'effective_profile': '1280x720@30:h264',
        'profile_status': 'selected',
        'log_seen': True,
        'observed_at_utc': '2026-12-27T01:02:00Z',
    }


def make_host_state(version):
    return {
        'package_version': version,
        'services': {
            'aa-system-helper.service': {'active': 'active', 'enabled': 'enabled'},
            'aa-receiver.service': {'active': 'inactive', 'enabled': 'disabled'},
        },
        'observed_at_utc': '2026-12-27T01:00:00Z',
    }


def receipt(paths, *, source_commit='1' * 40):
    baseline_rx = '9' * 64
    baseline_helper = 'a' * 64
    return {
        'schema': SCHEMA,
        'result': 'PASS',
        'generated_at_utc': '2026-12-27T01:05:00Z',
        'initial_state': make_host_state('0.0.0+git175.g6fce7b151054'),
        'final_state': make_host_state('1'),
        'runtime': {
            'source_commit': source_commit,
            'source_digest': 'a' * 64,
            'build_artifact_digest': 'b' * 64,
            'configuration_digest': 'c' * 64,
            'package_digest': 'e' * 64,
            'services': dict.fromkeys(UNITS, 'd' * 64),
            'model': 'synthetic Jetson',
            'build_options': {
                'CMAKE_BUILD_TYPE': 'Release',
                'AA_ENABLE_DEB_PACKAGE': 'ON',
                'AA_ENABLE_GPU_V4L2': 'OFF',
                'AA_ENABLE_TEST_HELPER_BUS': 'OFF',
                'AA_ENABLE_ASAN': 'OFF',
            },
        },
        'build_equivalence': {
            'strip_install_verified': True,
            'build_binaries': dict(BUILD_BINS),
            'packaged_files': dict(PACKAGED_FILES),
            'elf_hardening_checked': sorted(PACKAGED_FILES),
            'elf_hardening_failures': [],
        },
        'installed_smokes': {
            'wired': {
                'result': 'PASS',
                'receiver_sha256': PACKAGED_FILES['usr/bin/aa-wired-receiver'],
                'display_sha256': PACKAGED_FILES['usr/bin/aa-dummy-display'],
                'observed_at_utc': '2026-12-27T01:01:00Z',
            },
            'wireless': {
                'result': 'PASS',
                'receiver_sha256': PACKAGED_FILES['usr/bin/aa-wireless-receiver'],
                'display_sha256': PACKAGED_FILES['usr/bin/aa-dummy-display'],
                'observed_at_utc': '2026-12-27T01:01:30Z',
            },
        },
        'inventory': dict.fromkeys(('before', 'install', 'upgrade', 'after_phone', 'rollback'), 'f' * 64),
        'steps': {
            'install': {
                'version': '1',
                'package_digest': '1' * 64,
                'started_at_utc': '2026-12-27T01:00:00Z',
                'finished_at_utc': '2026-12-27T01:00:05Z',
                'elapsed_ns': 5_000_000_000,
                'adopt_verified': True,
                'probe': make_probe('1', rx_sha=baseline_rx, helper_sha=baseline_helper),
            },
            'upgrade': {
                'version': '2',
                'package_digest': 'e' * 64,
                'started_at_utc': '2026-12-27T01:00:10Z',
                'finished_at_utc': '2026-12-27T01:00:15Z',
                'elapsed_ns': 5_000_000_000,
                'adopt_verified': True,
                'probe': make_probe('2'),
            },
            'rollback': {
                'version': '1',
                'package_digest': '1' * 64,
                'started_at_utc': '2026-12-27T01:02:00Z',
                'finished_at_utc': '2026-12-27T01:02:12Z',
                'package_elapsed_ns': 4_000_000_000,
                'total_elapsed_ns': 12_000_000_000,
                'adopt_verified': True,
                'probe': make_probe('1', rx_sha=baseline_rx, helper_sha=baseline_helper),
                'projection': make_projection(rx_sha=baseline_rx),
            },
        },
        'exports': {mode: export_binding_digest(mode, path) for mode, path in paths.items()},
    }
