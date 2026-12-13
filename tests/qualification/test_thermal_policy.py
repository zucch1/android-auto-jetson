# SPDX-License-Identifier: GPL-3.0-or-later
"""Thermal policy retirement in wired qualification packages."""
from __future__ import annotations

import unittest

from check_wired import check
from common import EvidenceError, load
from fixture import PackageTest, rebind, write


class ThermalPolicyTests(PackageTest):
    def test_rehashed_legacy_result_reports_retirement(self) -> None:
        path = self.root / 'perf.json'
        result = load(path)
        result.values['thermal_policy'] = {'profile': 'orin-nano-cv-unavailable/1'}
        write(path, result.values)
        rebind(self.manifest, 'perf_30m')
        with self.assertRaisesRegex(EvidenceError, 'thermal policy .* is retired'):
            check(self.manifest)


if __name__ == '__main__':
    unittest.main()
