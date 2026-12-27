# SPDX-License-Identifier: GPL-3.0-or-later
"""Check installed evidence and the two bound phone exports, without contacting a target."""
from __future__ import annotations

import argparse
import hashlib
import json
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
PIN = 'android-auto-receiver.sha256'
GPU_VIDEO_PATHS = {'gpu_zero_copy', 'gpu_upload', 'gpu_blit'}
MIN_STEP_NS = 100_000_000  # 100 ms floor rejects bogus/synthetic sub-millisecond timings
MAX_ROLLBACK_NS = 60_000_000_000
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
JOURNALD_LIMITS = {
    'SystemMaxUse': '256M',
    'RuntimeMaxUse': '64M',
    'MaxRetentionSec': '14day',
    'RateLimitIntervalSec': '30s',
    'RateLimitBurst': '1000',
}
REQUIRED_PACKAGED_BINS = {
    'usr/bin/aa-wired-receiver',
    'usr/bin/aa-wireless-receiver',
    'usr/bin/aa-dummy-display',
    'usr/libexec/aa-system-helper',
}
BUILD_BINARY_KEYS = {'aa-wired-receiver', 'aa-wireless-receiver', 'aa-dummy-display'}
UTC_RE = re.compile(r'^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$')


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def digest(doc: Document, key: str) -> str:
    value = doc.text(key)
    require(re.fullmatch('[0-9a-f]{64}', value) is not None and value != '0' * 64,
            'INVALID_DIGEST:' + key)
    return value


def commit_sha(doc: Document, key: str) -> str:
    value = doc.text(key)
    require(re.fullmatch('[0-9a-f]{40}', value) is not None and value != '0' * 40,
            'INVALID_COMMIT:' + key)
    return value


def utc_timestamp(doc: Document, key: str) -> str:
    value = doc.text(key)
    require(UTC_RE.fullmatch(value) is not None, 'INVALID_TIMESTAMP:' + key)
    return value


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


def _perf_result_paths(mode: str, manifest_path: Path, manifest: Document) -> list[Path]:
    root = manifest_path.absolute().parent
    if mode == 'wired':
        return [root / manifest.child('perf_30m').text('path'),
                root / manifest.child('soak_2h').text('path')]
    perf = manifest.child('performance')
    return [root / perf.child('perf_30m').child('result').text('path'),
            root / perf.child('soak_2h').child('result').text('path')]


def export_binding_digest(mode: str, manifest_path: Path) -> str:
    """Pin provenance and result artifact digests, not editable prose like limitations."""
    manifest = load(manifest_path)
    if mode == 'wired':
        artifacts = {key: manifest.child(key).text('sha256')
                     for key in ('task30', 'task31', 'perf_30m', 'soak_2h',
                                 'session_trace', 'redacted_log')}
    else:
        perf = manifest.child('performance')
        artifacts = {
            'ap': manifest.child('ap').child('receipt').text('sha256'),
            'bluez': manifest.child('bluez').child('receipt').text('sha256'),
            'session': manifest.child('session').child('receipt').text('sha256'),
            'perf_30m_result': perf.child('perf_30m').child('result').text('sha256'),
            'perf_30m_receipt': perf.child('perf_30m').child('receipt').text('sha256'),
            'soak_2h_result': perf.child('soak_2h').child('result').text('sha256'),
            'soak_2h_receipt': perf.child('soak_2h').child('receipt').text('sha256'),
            'recovery': manifest.child('recovery').child('receipt').text('sha256'),
        }
    payload = {'provenance': manifest.child('provenance').values, 'artifacts': artifacts}
    return hashlib.sha256(json.dumps(payload, sort_keys=True).encode()).hexdigest()


def differences(
    mode: str,
    runtime: Document | None,
    manifest: Document,
    *,
    build_equivalence: Document | None = None,
    manifest_path: Path | None = None,
) -> list[str]:
    """Perf v2-v4 reserve package_digest=null. Bind the installed dependency and binaries."""
    prov = manifest.child('provenance')
    pins = prov.child('dependency_versions').values
    reasons = []
    for key in sorted(DIGESTS):
        value = pins.get(PIN) if key == 'package_digest' else prov.values.get(key)
        if not value or (runtime and value != runtime.get(key)):
            reasons.append(key)
    commit = pins.get('source_commit')
    if not commit or (runtime and commit != runtime.get('source_commit')):
        reasons.append('source_commit')

    # Verify the actual receiver and display binaries that ran the soaks match either
    # the packaged files or the verified unstripped build-tree binaries (Decision A).
    receiver_bin = 'aa-wired-receiver' if mode == 'wired' else 'aa-wireless-receiver'
    for binary in (receiver_bin, 'aa-dummy-display'):
        pin_key = f'{binary}.sha256'
        recorded = pins.get(pin_key)
        if not recorded:
            reasons.append(pin_key)
        elif build_equivalence is not None:
            allowed = {build_equivalence.child('packaged_files').values.get(f'usr/bin/{binary}')}
            if build_equivalence.get('strip_install_verified') is True:
                allowed.add(build_equivalence.child('build_binaries').values.get(binary))
            if recorded not in allowed:
                reasons.append(pin_key)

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

    # Reject GPU video paths in perf results when the candidate package has GPU video off.
    if runtime is not None and manifest_path is not None:
        gpu_flag = runtime.child('build_options').text('AA_ENABLE_GPU_V4L2')
        if gpu_flag == 'OFF':
            for perf_path in _perf_result_paths(mode, manifest_path, manifest):
                if perf_path.is_file():
                    perf_doc = load(perf_path)
                    video_setup = perf_doc.values.get('video_setup')
                    if isinstance(video_setup, dict):
                        presented = video_setup.get('presented_paths') or []
                        if any(p in GPU_VIDEO_PATHS for p in presented):
                            reasons.append('gpu_video_path_with_gpu_off_package')
                            break
    return reasons


def assess(
    paths: dict[str, Path],
    runtime: Document | None,
    *,
    build_equivalence: Document | None = None,
) -> list[str]:
    issues = []
    for mode, checker in MODES.items():
        path = paths[mode]
        try:
            manifest = load(package_file(path.parent, path.name))
            reasons = differences(mode, runtime, manifest,
                                  build_equivalence=build_equivalence,
                                  manifest_path=path)
            if reasons:
                issues.append(f'{mode}: repeat 30m and 2h runs (missing or different {", ".join(reasons)})')
            checker(path)
        except (EvidenceError, OSError, ValueError, RecursionError) as error:
            code = error.code if isinstance(error, EvidenceError) else type(error).__name__
            issues.append(f'{mode}: incomplete or invalid export ({code})')
    return issues


def validate_build_equivalence(doc: Document) -> Document:
    eq = doc.child('build_equivalence', fields={
        'strip_install_verified', 'build_binaries', 'packaged_files',
        'elf_hardening_checked', 'elf_hardening_failures',
    })
    eq.equal('strip_install_verified', True)
    build_bins = eq.child('build_binaries', fields=BUILD_BINARY_KEYS)
    for key in BUILD_BINARY_KEYS:
        digest(build_bins, key)
    packaged = eq.child('packaged_files')
    require(REQUIRED_PACKAGED_BINS <= set(packaged.values), 'MISSING_PACKAGED_FILES')
    for key in packaged.values:
        digest(packaged, key)
    checked = eq.array('elf_hardening_checked')
    require(REQUIRED_PACKAGED_BINS <= set(checked), 'INCOMPLETE_HARDENING_CHECK')
    require(eq.array('elf_hardening_failures') == [], 'ELF_HARDENING_FAILED')
    return eq


def validate_probe(
    probe_doc: Document,
    expected_version: str,
    expected_model: str,
    *,
    packaged_files: Document | None = None,
) -> None:
    probe_doc.keys({
        'model', 'arch', 'version', 'configuration_digest',
        'receiver_sha256', 'receiver_pin_sha256', 'services',
        'dbus', 'journald', 'observed_at_utc',
    })
    probe_doc.equal('model', expected_model)
    probe_doc.equal('arch', 'aarch64')
    probe_doc.equal('version', expected_version)
    digest(probe_doc, 'configuration_digest')
    receiver_sha = digest(probe_doc, 'receiver_sha256')
    probe_doc.equal('receiver_pin_sha256', receiver_sha)
    utc_timestamp(probe_doc, 'observed_at_utc')

    services = probe_doc.child('services', fields=UNITS)
    expected_specs = {
        'aa-system-helper.service': (
            '/usr/lib/systemd/system/aa-system-helper.service',
            '/usr/libexec/aa-system-helper',
            {'none'},
            'usr/libexec/aa-system-helper',
        ),
        'aa-receiver.service': (
            '/usr/lib/systemd/user/aa-receiver.service',
            '/usr/bin/aa-wireless-receiver',
            {'none', 'hu_key_path_only'},
            'usr/bin/aa-wireless-receiver',
        ),
    }
    for name, (frag, exe, allowed_dropins, rel_bin) in expected_specs.items():
        svc = services.child(name, fields={
            'active', 'fragment_path', 'dropin_policy', 'need_daemon_reload',
            'restart', 'limit_core', 'limit_core_soft', 'main_pid',
            'exe_path', 'exe_sha256', 'file_sha256', 'unit_sha256', 'log_seen',
        })
        svc.equal('active', 'active')
        svc.equal('fragment_path', frag)
        require(svc.text('dropin_policy') in allowed_dropins, 'INVALID_DROPIN:' + name)
        svc.equal('need_daemon_reload', 'no')
        svc.equal('restart', 'on-failure')
        svc.equal('limit_core', '0')
        svc.equal('limit_core_soft', '0')
        require(svc.integer('main_pid') > 0, 'INVALID_PID:' + name)
        svc.equal('exe_path', exe)
        file_sha = digest(svc, 'file_sha256')
        svc.equal('exe_sha256', file_sha)
        digest(svc, 'unit_sha256')
        svc.equal('log_seen', True)
        if name == 'aa-receiver.service':
            require(file_sha == receiver_sha, 'RECEIVER_SHA_MISMATCH')
        if packaged_files is not None:
            require(file_sha == packaged_files.text(rel_bin), 'PACKAGED_BINARY_MISMATCH:' + name)

    dbus = probe_doc.child('dbus', fields={'helper_name_owned', 'receiver_introspected'})
    dbus.equal('helper_name_owned', True)
    dbus.equal('receiver_introspected', True)

    journald = probe_doc.child('journald', fields={'active', 'limits'})
    journald.equal('active', True)
    limits = journald.child('limits', fields=set(JOURNALD_LIMITS))
    for k, v in JOURNALD_LIMITS.items():
        limits.equal(k, v)


def validate_host_state(doc: Document, key: str, *, allow_none_version: bool) -> Document:
    state = doc.child(key, fields={'package_version', 'services', 'observed_at_utc'})
    version = state.get('package_version')
    if version is None:
        require(allow_none_version, 'MISSING_FINAL_VERSION')
    else:
        require(isinstance(version, str) and re.fullmatch(r'[0-9][0-9A-Za-z.+~:-]*', version) is not None,
                'INVALID_STATE_VERSION')
    utc_timestamp(state, 'observed_at_utc')
    services = state.child('services', fields=UNITS)
    for unit in UNITS:
        svc = services.child(unit, fields={'active', 'enabled'})
        svc.text('active')
        svc.text('enabled')
    return state


def validate(doc: Document, paths: dict[str, Path], *, expected_commit: str | None = None) -> None:
    eq = validate_build_equivalence(doc)
    failures = assess(paths, doc.child('runtime'), build_equivalence=eq)
    require(not failures, ' / '.join(failures))
    check_bindings(doc, paths, expected_commit=expected_commit)


def check_bindings(
    doc: Document,
    paths: dict[str, Path],
    *,
    expected_commit: str | None = None,
) -> None:
    """For callers that have already run both transport checkers."""
    doc.keys({
        'schema', 'result', 'generated_at_utc', 'initial_state', 'final_state',
        'runtime', 'build_equivalence', 'installed_smokes', 'steps',
        'inventory', 'exports',
    })
    doc.equal('schema', SCHEMA)
    doc.equal('result', 'PASS')
    utc_timestamp(doc, 'generated_at_utc')

    initial = validate_host_state(doc, 'initial_state', allow_none_version=True)
    final = validate_host_state(doc, 'final_state', allow_none_version=False)
    for unit in UNITS:
        final.child('services').child(unit).equal(
            'enabled', initial.child('services').child(unit).text('enabled')
        )

    runtime = doc.child('runtime', fields=DIGESTS | {'source_commit', 'services', 'model', 'build_options'})
    model = runtime.text('model')
    require('Jetson' in model, 'NOT_JETSON')
    source_commit = commit_sha(runtime, 'source_commit')
    if expected_commit is not None:
        require(source_commit == expected_commit, 'COMMIT_MISMATCH')
    for key in DIGESTS:
        digest(runtime, key)
    validate_build_options(runtime.child('build_options'))
    services = runtime.child('services', fields=UNITS)
    for name in UNITS:
        digest(services, name)

    eq = validate_build_equivalence(doc)
    packaged_files = eq.child('packaged_files')

    # Verify short installed-package smokes (Decision A).
    smokes = doc.child('installed_smokes', fields=set(MODES))
    for mode, rel_rx in (('wired', 'usr/bin/aa-wired-receiver'),
                         ('wireless', 'usr/bin/aa-wireless-receiver')):
        smoke = smokes.child(mode, fields={'result', 'receiver_sha256', 'display_sha256', 'observed_at_utc'})
        smoke.equal('result', 'PASS')
        smoke.equal('receiver_sha256', packaged_files.text(rel_rx))
        smoke.equal('display_sha256', packaged_files.text('usr/bin/aa-dummy-display'))
        utc_timestamp(smoke, 'observed_at_utc')

    phases = ('install', 'upgrade', 'rollback')
    inventory = doc.child('inventory', fields={'before', 'after_phone', *phases})
    baseline = digest(inventory, 'before')
    for key in inventory.values:
        inventory.equal(key, baseline)

    steps = doc.child('steps', fields=set(phases))
    for phase in phases:
        expected_fields = {
            'version', 'package_digest', 'started_at_utc', 'finished_at_utc',
            'adopt_verified', 'probe',
        }
        if phase == 'rollback':
            expected_fields |= {'package_elapsed_ns', 'total_elapsed_ns', 'projection'}
        else:
            expected_fields.add('elapsed_ns')
        step = steps.child(phase, fields=expected_fields)
        version = step.text('version')
        require(re.fullmatch(r'[0-9][0-9A-Za-z.+~:-]*', version) is not None, 'INVALID_VERSION')
        digest(step, 'package_digest')
        utc_timestamp(step, 'started_at_utc')
        utc_timestamp(step, 'finished_at_utc')
        step.equal('adopt_verified', True)
        if phase == 'rollback':
            pkg_ns = step.integer('package_elapsed_ns')
            total_ns = step.integer('total_elapsed_ns')
            require(pkg_ns >= MIN_STEP_NS and total_ns >= pkg_ns and total_ns < MAX_ROLLBACK_NS,
                    'INVALID_TIME:rollback')
        else:
            elapsed = step.integer('elapsed_ns')
            require(elapsed >= MIN_STEP_NS, 'INVALID_TIME:' + phase)
        probe_doc = step.child('probe')
        validate_probe(
            probe_doc, version, model,
            packaged_files=packaged_files if phase == 'upgrade' else None,
        )
        if phase == 'rollback':
            proj = step.child('projection', fields={
                'owner_pid', 'owner_exe', 'owner_sha256', 'projection_token',
                'effective_path', 'effective_profile', 'profile_status',
                'log_seen', 'observed_at_utc',
            })
            require(proj.integer('owner_pid') > 0, 'INVALID_PROJECTION_PID')
            proj.equal('owner_exe', '/usr/bin/aa-wireless-receiver')
            proj.equal('owner_sha256', probe_doc.text('receiver_sha256'))
            require(proj.integer('projection_token') > 0, 'INVALID_PROJECTION_TOKEN')
            proj.text('effective_path')
            proj.text('effective_profile')
            proj.equal('profile_status', 'selected')
            proj.equal('log_seen', True)
            utc_timestamp(proj, 'observed_at_utc')

    first, second, last = (steps.child(name) for name in phases)
    for key in ('version', 'package_digest'):
        last.equal(key, first.get(key))
    final.equal('package_version', first.text('version'))
    require(first.get('package_digest') != second.get('package_digest'), 'SAME_PACKAGE')
    require(subprocess.run(['dpkg', '--compare-versions', first.text('version'), 'lt',
                            second.text('version')], capture_output=True).returncode == 0, 'NOT_UPGRADE')
    second.equal('package_digest', runtime.get('package_digest'))
    upgrade_probe = second.child('probe')
    runtime.equal('configuration_digest', upgrade_probe.text('configuration_digest'))
    for unit in UNITS:
        services.equal(unit, upgrade_probe.child('services').child(unit).text('unit_sha256'))

    exports = doc.child('exports', fields=set(MODES))
    for mode, path in paths.items():
        require(
            not differences(mode, runtime, load(path),
                            build_equivalence=eq, manifest_path=path),
            'RUNTIME_MISMATCH:' + mode,
        )
        exports.equal(mode, export_binding_digest(mode, path))


def check(path: Path, paths: dict[str, Path] | None = None, *, expected_commit: str | None = None) -> None:
    root = path.absolute().parent
    scan(root)
    doc = load(package_file(root, path.name))
    doc.equal('result', 'PASS')
    validate(
        doc,
        paths or {mode: root / f'{mode}.json' for mode in MODES},
        expected_commit=expected_commit,
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('manifest', type=Path)
    parser.add_argument('--plan', action='store_true', help='report known gaps before deployment')
    parser.add_argument('--expected-commit', default=None, help='require runtime.source_commit to match')
    args = parser.parse_args()
    try:
        if args.plan:
            paths = {mode: args.manifest.parent / f'{mode}.json' for mode in MODES}
            issues = assess(paths, None)
            print(*issues, 'Live comparison with the installed candidate still required.', sep='\n')
            return int(bool(issues))
        check(args.manifest, expected_commit=args.expected_commit)
    except (EvidenceError, OSError, ValueError, RecursionError) as error:
        print('installed-check: FAIL', error.code if isinstance(error, EvidenceError) else type(error).__name__)
        return 1
    print('installed-check: PASS evidence contract only')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
