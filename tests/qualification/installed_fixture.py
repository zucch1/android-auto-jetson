# SPDX-License-Identifier: GPL-3.0-or-later
"""Synthetic receipts for the readiness and installed checker tests only."""
from check_installed import CHECKS, SCHEMA, UNITS, sha


def receipt(paths):
    return {
        'schema': SCHEMA, 'result': 'PASS', 'rollback_projection': True,
        'runtime': {'source_digest': 'a' * 64, 'build_artifact_digest': 'b' * 64,
                    'configuration_digest': 'c' * 64, 'package_digest': 'e' * 64,
                    'services': dict.fromkeys(UNITS, 'd' * 64), 'model': 'synthetic Jetson',
                    'build_options': {
                        'CMAKE_BUILD_TYPE': 'Release',
                        'AA_ENABLE_DEB_PACKAGE': 'ON',
                        'AA_ENABLE_GPU_V4L2': 'OFF',
                        'AA_ENABLE_TEST_HELPER_BUS': 'OFF',
                        'AA_ENABLE_ASAN': 'OFF',
                    }},
        'inventory': dict.fromkeys(('before', 'install', 'upgrade', 'after_phone', 'rollback'), 'f' * 64),
        'steps': {phase: dict(version=version, package_digest=pin * 64,
                              elapsed_ns=1000, checks=dict.fromkeys(CHECKS, True))
                  for phase, version, pin in [('install', '1', '1'), ('upgrade', '2', 'e'),
                                              ('rollback', '1', '1')]},
        'manifests': {mode: sha(path) for mode, path in paths.items()},
    }
