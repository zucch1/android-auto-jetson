# SPDX-License-Identifier: GPL-3.0-or-later
"""Check installed evidence and the two bound phone exports, without contacting a target."""
from __future__ import annotations

import argparse
import hashlib
from pathlib import Path
import re
import subprocess

import check_wired
import check_wireless
from check_privacy import scan
from common import Document, EvidenceError, load, package_file, require

SCHEMA = 'aa-installed-qualification/1'
MODES = {'wired': check_wired.check, 'wireless': check_wireless.check}
UNITS = {'aa-receiver.service', 'aa-system-helper.service'}
DIGESTS = {'source_digest', 'build_artifact_digest', 'configuration_digest', 'package_digest'}
CHECKS = {'payload', 'hardening', 'helper', 'receiver', 'introspection', 'journal',
          'retention', 'core_limits', 'supervision', 'receiver_pin'}
PIN = 'android-auto-receiver.sha256'
BUILD_OPTION_KEYS = {
    'CMAKE_BUILD_TYPE', 'AA_ENABLE_DEB_PACKAGE', 'AA_ENABLE_GPU_V4L2',
    'AA_ENABLE_TEST_HELPER_BUS', 'AA_ENABLE_ASAN',
}
FIXED_BUILD_OPTIONS = {
    'CMAKE_BUILD_TYPE': 'Release',
    'AA_ENABLE_DEB_PACKAGE': 'ON',
    'AA_ENABLE_TEST_HELPER_BUS': 'OFF',
    'AA_ENABLE_ASAN': 'OFF',
}


def parse_build_options(raw: str) -> dict[str, str]:
    require(bool(raw.strip()), 'MISSING_BUILD_OPTIONS')
    options: dict[str, str] = {}
    for item in raw.split(','):
        require('=' in item, 'INVALID_BUILD_OPTIONS')
        key, value = (part.strip() for part in item.split('=', 1))
        require(bool(key) and key not in options, 'INVALID_BUILD_OPTIONS')
        options[key] = value
    validate_build_options(Document.parse(options))
    return options


def validate_build_options(options: Document) -> None:
    options.keys(BUILD_OPTION_KEYS)
    for key, expected in FIXED_BUILD_OPTIONS.items():
        options.equal(key, expected)
    require(options.text('AA_ENABLE_GPU_V4L2') in {'ON', 'OFF'},
            'INVALID_BUILD_OPTION:AA_ENABLE_GPU_V4L2')


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def digest(doc: Document, key: str) -> str:
    value = doc.text(key)
    require(re.fullmatch('[0-9a-f]{64}', value) is not None, 'INVALID_DIGEST:' + key)
    return value


def differences(runtime: Document | None, manifest: Document) -> list[str]:
    """Perf v2-v4 reserve package_digest=null. Bind the installed dependency instead."""
    prov = manifest.child('provenance')
    pins = prov.child('dependency_versions').values
    reasons = []
    for key in sorted(DIGESTS):
        value = pins.get(PIN) if key == 'package_digest' else prov.values.get(key)
        if not value or (runtime and value != runtime.get(key)):
            reasons.append(key)
    services = {}
    for raw in prov.array('service_definitions'):
        service = Document.parse(raw)
        name = service.text('name')
        require(name not in services, 'DUPLICATE_SERVICE')
        services[name] = service.text('digest')
    for name in sorted(UNITS):
        if name not in services or (runtime and services[name] != runtime.child('services').get(name)):
            reasons.append(name)
    if set(services) - UNITS:
        reasons.append('unexpected service')
    if runtime and manifest.child('target').text('model') != runtime.text('model'):
        reasons.append('target model')
    return reasons


def assess(paths: dict[str, Path], runtime: Document | None) -> list[str]:
    issues = []
    for mode, checker in MODES.items():
        path = paths[mode]
        try:
            reasons = differences(runtime, load(package_file(path.parent, path.name)))
            if reasons:
                issues.append(f'{mode}: repeat 30m and 2h runs (missing or different {", ".join(reasons)})')
            checker(path)
        except (EvidenceError, OSError, ValueError, RecursionError) as error:
            code = error.code if isinstance(error, EvidenceError) else type(error).__name__
            issues.append(f'{mode}: incomplete or invalid export ({code})')
    return issues


def validate(doc: Document, paths: dict[str, Path]) -> None:
    failures = assess(paths, doc.child('runtime'))
    require(not failures, ' / '.join(failures))
    check_bindings(doc, paths)


def check_bindings(doc: Document, paths: dict[str, Path]) -> None:
    """For callers that have already run both transport checkers."""
    doc.keys({'schema', 'result', 'runtime', 'steps', 'inventory', 'manifests', 'rollback_projection'})
    doc.equal('schema', SCHEMA)
    doc.equal('result', 'PASS')
    doc.equal('rollback_projection', True)
    runtime = doc.child('runtime', fields=DIGESTS | {'services', 'model', 'build_options'})
    require('Jetson' in runtime.text('model'), 'NOT_JETSON')
    for key in DIGESTS:
        digest(runtime, key)
    validate_build_options(runtime.child('build_options'))
    services = runtime.child('services', fields=UNITS)
    for name in UNITS:
        digest(services, name)
    phases = ('install', 'upgrade', 'rollback')
    inventory = doc.child('inventory', fields={'before', 'after_phone', *phases})
    baseline = digest(inventory, 'before')
    for key in inventory.values:
        inventory.equal(key, baseline)
    steps = doc.child('steps', fields=set(phases))
    for phase in phases:
        step = steps.child(phase, fields={'version', 'package_digest', 'elapsed_ns', 'checks'})
        require(re.fullmatch(r'[0-9][0-9A-Za-z.+~:-]*', step.text('version')) is not None,
                'INVALID_VERSION')
        digest(step, 'package_digest')
        elapsed = step.integer('elapsed_ns')
        require(elapsed > 0 and (phase != 'rollback' or elapsed < 60_000_000_000),
                'INVALID_TIME:' + phase)
        checks = step.child('checks', fields=CHECKS)
        for key in CHECKS:
            checks.equal(key, True)
    first, second, last = (steps.child(name) for name in phases)
    for key in ('version', 'package_digest'):
        last.equal(key, first.get(key))
    require(first.get('package_digest') != second.get('package_digest'), 'SAME_PACKAGE')
    require(subprocess.run(['dpkg', '--compare-versions', first.text('version'), 'lt',
                            second.text('version')], capture_output=True).returncode == 0, 'NOT_UPGRADE')
    second.equal('package_digest', runtime.get('package_digest'))
    manifests = doc.child('manifests', fields=set(MODES))
    for mode, path in paths.items():
        require(not differences(runtime, load(path)), 'RUNTIME_MISMATCH:' + mode)
        manifests.equal(mode, sha(path))


def check(path: Path, paths: dict[str, Path] | None = None) -> None:
    root = path.absolute().parent
    scan(root)
    doc = load(package_file(root, path.name))
    doc.equal("result", "PASS")
    validate(doc,
             paths or {mode: root / f'{mode}.json' for mode in MODES})


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('manifest', type=Path)
    parser.add_argument('--plan', action='store_true', help='report known gaps before deployment')
    args = parser.parse_args()
    try:
        if args.plan:
            paths = {mode: args.manifest.parent / f'{mode}.json' for mode in MODES}
            issues = assess(paths, None)
            print(*issues, 'Live comparison with the installed candidate still required.', sep='\n')
            return int(bool(issues))
        check(args.manifest)
    except (EvidenceError, OSError, ValueError, RecursionError) as error:
        print('installed-check: FAIL', error.code if isinstance(error, EvidenceError) else type(error).__name__)
        return 1
    print('installed-check: PASS evidence contract only')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
