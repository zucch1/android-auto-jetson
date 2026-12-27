# SPDX-License-Identifier: GPL-3.0-or-later
"""A synthetic live session of the installed package. Never evidence."""
from __future__ import annotations

import copy
import json
from pathlib import Path

import fixture
import test_wireless as wireless
from fixture import binding, write
import check_installed as installed
import aa_drive_smoke
import aa_video_setup
import installed_probe as probe

INITIAL, A, B = '0.0.0+git175.gaaaaaaaaaaaa', '0.0.0+git180.gbbbbbbbbbbbb', '0.0.0+git190.gcccccccccccc'
NAMES = ('aa-wired-receiver', 'aa-wireless-receiver', installed.DISPLAY)


def package(version: str, mark: str) -> dict:
    return {'version': version, 'sha256': mark * 64, 'files_digest': mark * 63 + '0',
            'programs': {**{f'usr/bin/{name}': mark * 63 + str(index) for index, name in enumerate(NAMES, 1)},
                         'usr/libexec/aa-system-helper': mark * 63 + '4'},
            'units': {unit: mark * 63 + str(index) for index, unit in enumerate(installed.UNITS, 5)}}


def packages(commit: str) -> dict:
    return {'commit': commit, 'source_digest': 'e' * 64, 'gpu': True, 'A': package(A, 'a'), 'B': package(B, 'b'),
            'build': {name: 'f' * 63 + str(index) for index, name in enumerate(NAMES)}}


def observation(package: dict, run: str, *, active: bool = True, back: str = '') -> dict:
    """A healthy Jetson with this package installed by this deploy run."""
    services = {}
    for unit, executable in probe.EXECUTABLES.items():
        running = active or unit == probe.HELPER
        services[unit] = {'ActiveState': 'active' if running else 'inactive', 'UnitFileState': 'enabled',
                          'FragmentPath': installed.UNITS[unit], 'DropInPaths': '', 'NeedDaemonReload': 'no',
                          'Restart': 'on-failure', 'LimitCORE': '0', 'LimitCORESoft': '0', 'logged': True,
                          'running_sha256': package['programs'][executable[1:]] if running else ''}
    receiver = package['programs']['usr/bin/aa-wireless-receiver']
    return {'observed_utc': '2026-01-10T00:00:00+00:00', 'model': 'synthetic Jetson', 'version': package['version'],
            'files_digest': package['files_digest'], 'config_digest': 'c' * 64, 'receiver_sha256': receiver,
            'receiver_pin': receiver, 'credential': 'ok', 'journald': dict(probe.JOURNALD),
            'receiver_introspected': active, 'helper_on_bus': True, 'services': services,
            'deploy': {'version': package['version'], 'package_sha256': package['sha256'], 'rollback_to': back, 'run': run},
            'infotainment': {'HEAD': '9' * 40, 'main.qml': '8' * 64}, 'projection': None}


def smoke(transport: str, finished: str, programs: dict) -> dict:
    """A drive smoke of the packaged programs that passes the soak gate."""
    setup = aa_video_setup.SETUPS['gpu-1080p60']
    result = {
        'schema': aa_drive_smoke.SCHEMA, 'transport': transport, 'verdict': 'PASS', 'duration_s': 600,
        'phone_serial': 'TESTPHONE01', 'finished_utc': finished, 'display_exit': 0, 'video_profiles': setup.offer,
        'configuration': aa_drive_smoke.setup_configuration(setup),
        'binaries': {'receiver': {'path': '/usr/bin/x', 'sha256': programs[f'usr/bin/aa-{transport}-receiver']},
                     'display': {'path': '/usr/bin/y', 'sha256': programs['usr/bin/' + installed.DISPLAY]}},
        'video_setup': {'name': setup.name, 'negotiated_profiles': [setup.profile], 'presented_paths': [setup.video_path]}}
    if transport == 'wireless':
        usb = {'readable': True, 'phone_attached': True, 'aoa_attached': False}
        power = {'usb_powered': True, 'level': 85, 'status': 2, 'temperature_c': 29.5}
        result.update(phone_id=4, ap_interface='wlan0', ap_channel=36, link={
            'phone_usb_cabled': True, 'adb_bound': True, 'adb_bound_after': True,
            'phone_power': {'before': power, 'after': power},
            'host_usb': {'before': usb, 'during': [{'t_s': float(t), **usb} for t in range(0, 601, 30)], 'after': usb}})
    return result


def session(commit: str = '1' * 40) -> dict[str, dict]:
    """The files of a successful session, by their path in the session folder."""
    made = packages(commit)
    rolled = observation(made['A'], '20260110T040000Z-5-rollback')
    rolled['projection'] = {'projecting': True, 'owned_by_service': True,
                            'resumed_epoch': installed.moment('20260110T040042Z-5-rollback')}
    files = {
        'packages.json': made,
        'before.json': observation(package(INITIAL, 'd'), '20260109T000000Z-1-deploy', active=False),
        'installed.json': observation(made['A'], '20260110T010000Z-2-deploy', back=INITIAL),
        'upgraded.json': observation(made['B'], '20260110T020000Z-3-deploy', back=A),
        'rolled-back.json': rolled,
        'final.json': observation(made['B'], '20260110T050000Z-6-deploy', active=False, back=A)}
    for transport, finished in (('wired', '02:30'), ('wireless', '03:00')):
        files[f'{transport}/result.json'] = smoke(
            transport, f'2026-01-10T{finished}:00+00:00', made['B']['programs'])
    return files


def bind_soaks(folders: dict[str, Path], made: dict, before: dict) -> None:
    """Make the synthetic wired and wireless exports come from the proven build tree."""
    provenance = {'source_digest': made['source_digest'], 'build_artifact_digest': 'b' * 64,
                  'configuration_digest': before['config_digest'],
                  'service_definitions': [{'name': n, 'digest': d} for n, d in made['B']['units'].items()],
                  'dependency_versions': {'source_commit': made['commit'],
                                          probe.PACKAGE + '.sha256': made['B']['sha256']},
                  'target_hardware_state': {'model': before['model']},
                  'package_digest': None, 'equivalence_status': 'provisional'}
    for transport, folder in folders.items():
        manifest = folder / f'{transport}.json'
        document = json.loads(manifest.read_text())
        document['provenance'] = provenance
        for stage in ('perf_30m', 'soak_2h'):
            owner, key = (document, stage) if transport == 'wired' else (document['performance'][stage], 'result')
            path = folder / owner[key]['path']
            result = json.loads(path.read_text())
            result['provenance'] = provenance
            result['build']['binaries'] = {
                role: {'launched': name, 'sha256': made['build'][name]}
                for role, name in (('receiver', f'aa-{transport}-receiver'), ('display', installed.DISPLAY))}
            result['video_setup'] = {'name': 'gpu-1080p60', 'negotiated_profiles': ['1920x1080@60:h264'],
                                     'presented_paths': ['gpu_zero_copy']}
            write(path, result)
            owner[key] = binding(path)
        write(manifest, document)


def make_session(folder: Path, exports: dict[str, Path], commit: str = '1' * 40) -> None:
    """Write a whole successful session, and soak exports that belong to it."""
    for export in exports.values():
        export.mkdir(parents=True, exist_ok=True)
    fixture.make_package(exports['wired'], version=4)
    wireless.make_package(exports['wireless'])
    files = session(commit)
    bind_soaks(exports, files['packages.json'], files['before.json'])
    ran = files['packages.json']['B']['programs']
    result = json.loads((exports['wired'] / 'recovery.json').read_text())
    result.update(host='sha256:' + 'a' * 16, wall_ms=900000, finished_utc='2026-01-10T03:30:00+00:00',
                  receiver_sha256=ran['usr/bin/aa-wired-receiver'], display_sha256=ran['usr/bin/' + installed.DISPLAY])
    for name, value in {**files, 'recovery.json': result}.items():
        (folder / name).parent.mkdir(parents=True, exist_ok=True)
        write(folder / name, copy.deepcopy(value))
