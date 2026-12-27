#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Judge the qualification of the installed package. Never contacts or changes a target.

  prove    before anything is installed: tie the kept build tree to package B
  session  judge the files of a live session, step by step, and write the receipt
  check    judge the committed receipt again

The live steps are in docs/qualification/installed-runbook.md.
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import sys
import tempfile
from collections.abc import Callable

import check_wired
import check_wireless
import installed_probe as probe
from check_privacy import check_json_values
from common import Document, EvidenceError, load, require
from results import recovery

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/wired-qa'))
import aa_drive_smoke
import aa_video_setup

SCHEMA = 'aa-installed-qualification/1'
SOAKS = {'wired': check_wired.check, 'wireless': check_wireless.check}
UNITS = {probe.HELPER: '/usr/lib/systemd/system/aa-system-helper.service',
         probe.RECEIVER: '/usr/lib/systemd/user/aa-receiver.service'}
DISPLAY = 'aa-dummy-display'
ROLLBACK_LIMIT_S = 60
DEPENDENCIES = ('bluez', 'libgstreamer1.0-0', 'libqt6core6t64', 'libssl3t64', 'network-manager',
                'pipewire', 'wireplumber')


def output(*command: object) -> str:
    result = subprocess.run([str(word) for word in command], capture_output=True, text=True, check=False)
    require(result.returncode == 0, f'{command[0]} failed: {result.stderr.strip()[-300:]}')
    return result.stdout.strip()


def git(*args: str) -> str:
    return output('git', '-C', ROOT, *args)


def not_older(version: str, than: str) -> bool:
    return subprocess.run(['dpkg', '--compare-versions', version, 'ge', than], check=False).returncode == 0


# --- prove -----------------------------------------------------------------

def programs(root: Path) -> dict[str, str]:
    """Hash every program and library. The package names a library by its SONAME; the stage does not."""
    names = [str(path.relative_to(root)) for path in root.rglob('*')]
    return {re.sub(r'\.so\..*', '.so', name): digest for name, digest in probe.file_hashes(root, names).items()
            if (root / name).read_bytes()[:8].startswith((b'\x7fELF', b'!<arch>\n'))}


def read_package(deb: Path, root: Path) -> dict:
    require(output('dpkg-deb', '-f', deb, 'Package') == probe.PACKAGE, f'{deb.name} is another package')
    require(output('dpkg-deb', '-f', deb, 'Architecture') == 'arm64', f'{deb.name} is not an ARM64 package')
    output('dpkg-deb', '-x', deb, root)
    names = [str(path.relative_to(root)) for path in root.rglob('*')]
    return {'version': output('dpkg-deb', '-f', deb, 'Version'),
            'sha256': hashlib.sha256(deb.read_bytes()).hexdigest(),
            'files_digest': probe.digest(probe.file_hashes(root, names)), 'programs': programs(root),
            'units': {unit: hashlib.sha256((root / path[1:]).read_bytes()).hexdigest()
                      for unit, path in UNITS.items()}}


def prove(a: Path, b: Path, build: Path) -> dict:
    """The kept build tree, installed and stripped, must be exactly what package B holds."""
    require(platform.machine() == 'aarch64',
            'run this on the Jetson: on x86, strip leaves ARM64 files as they are and still succeeds')
    commit = output('dpkg-deb', '-f', b, 'X-AA-Source-Commit')
    require(re.fullmatch('[0-9a-f]{40}', commit) is not None,
            f'{b.name} names no source commit: assemble it from a clean checkout')
    require(git('rev-parse', 'HEAD') == commit and not git('status', '--porcelain'),
            f'this checkout must be a clean checkout of {commit}')
    git('merge-base', '--is-ancestor', commit, 'origin/main')
    cache = dict(re.findall(r'^(\w+):\w+=(.*)$', (build / 'CMakeCache.txt').read_text(), re.MULTILINE))
    source = Path(cache.get('CMAKE_HOME_DIRECTORY', '/nowhere')).resolve()
    require(source == ROOT, f'the build tree was configured from {source}, not from this checkout')
    require(cache.get('CMAKE_BUILD_TYPE') == 'Release', 'the build tree is not a Release build')
    pending = output('ninja', '-C', build, '-n', 'receiver-deb-binaries')
    require(not re.search('Building|Linking|Generating|Re-running', pending),
            'the build tree is older than its sources: build it, stage it and assemble the package again')
    with tempfile.TemporaryDirectory(prefix='aa-prove-') as scratch:
        packages = {name: read_package(deb, Path(scratch, name)) for name, deb in (('A', a), ('B', b))}
        stage = Path(scratch, 'stage')
        result = subprocess.run(['cmake', '--install', build, '--prefix', '/usr', '--component', 'receiver-deb',
                                 '--strip'], env={**os.environ, 'DESTDIR': str(stage)},
                                capture_output=True, text=True, check=False)
        require(result.returncode == 0, f'cmake --install failed: {result.stderr[-300:]}')
        require(programs(stage) == packages['B']['programs'], 'the build tree does not give the files in package B')
    names = ('aa-wired-receiver', 'aa-wireless-receiver', DISPLAY)
    return {'commit': commit, 'source_digest': probe.digest(git('ls-tree', '-r', commit)),
            'gpu': cache.get('AA_ENABLE_GPU_V4L2') == 'ON',
            'build': {name: hashlib.sha256((build / name).read_bytes()).hexdigest() for name in names},
            **packages}


def soak_provenance(packages: dict, before: dict) -> dict:
    """What the soak tools record with each run. The probe gives the same values after the install."""
    versions = {name: output('dpkg-query', '-W', '-f=${Version}', name) for name in DEPENDENCIES}
    return {'source_digest': packages['source_digest'], 'build_artifact_digest': probe.digest(packages['build']),
            'configuration_digest': before['config_digest'],
            'service_definitions': [{'name': unit, 'digest': digest}
                                    for unit, digest in packages['B']['units'].items()],
            'dependency_versions': {**versions, 'kernel': platform.release(), 'source_commit': packages['commit'],
                                    probe.PACKAGE: packages['B']['version'],
                                    probe.PACKAGE + '.sha256': packages['B']['sha256']},
            'target_hardware_state': {'model': before['model'], 'machine': platform.machine()},
            'package_digest': None, 'equivalence_status': 'provisional'}


# --- judge -----------------------------------------------------------------

def moment(run: str) -> float:
    """When a deploy tool run started, from its name."""
    try:
        return datetime.strptime(run[:16], '%Y%m%dT%H%M%SZ').replace(tzinfo=timezone.utc).timestamp()
    except ValueError as error:
        raise EvidenceError('the deploy tool recorded no run') from error


def healthy(seen: dict) -> None:
    """True of every observation, before the first install too."""
    problems = [line for line in probe.describe(seen) if line.startswith('FIX')]
    require(not problems, '; '.join(problems))
    require(seen['credential'] == 'ok', seen['credential'])
    require(seen['journald'] == probe.JOURNALD, f"journald limits are {seen['journald']}, not {probe.JOURNALD}")
    require(seen['helper_on_bus'], 'the helper does not answer on the system bus')
    require(bool(seen['config_digest']), 'ap.conf or session.uid is missing')
    require(bool(seen['infotainment']['HEAD']), 'the infotainment checkout was not found')


def judge_before(receipt: dict) -> None:
    packages, before = receipt['packages'], receipt['before']
    healthy(before)
    a, b = packages['A']['version'], packages['B']['version']
    require(not_older(a, before['version']), f"package A ({a}) is older than the installed {before['version']}")
    require(a != b and not_older(b, a), f'package B ({b}) is not newer than package A ({a})')


def judge_installed(receipt: dict, step: str, name: str, after: str, *, running: bool = True) -> None:
    """The step's observation shows package `name`, healthy, put there after the step `after`."""
    seen, package, before = receipt[step], receipt['packages'][name], receipt['before']
    healthy(seen)
    require(seen['version'] == package['version'] and seen['files_digest'] == package['files_digest'],
            f"the installed files are not package {name} ({package['version']})")
    deploy = seen['deploy']
    require(deploy['package_sha256'] == package['sha256'], f'the deploy tool installed another file than package {name}')
    require(deploy['run'] > receipt[after]['deploy']['run'], f'nothing was deployed after the step "{after}"')
    require(deploy['run'].endswith('-rollback' if step == 'rolled-back' else '-deploy'), 'the wrong deploy action ran last')
    require(seen['model'] == before['model'] and seen['config_digest'] == before['config_digest'],
            'the Jetson or its receiver configuration changed since "before"')
    require(seen['infotainment'] == before['infotainment'], 'files in the infotainment checkout changed since "before"')
    for unit, executable in probe.EXECUTABLES.items():
        service = seen['services'][unit]
        require(service['FragmentPath'] == UNITS[unit] and service['NeedDaemonReload'] == 'no'
                and service['LimitCORE'] == service['LimitCORESoft'] == '0' and service['Restart'] == 'on-failure',
                f'{unit} does not run with the packaged unit')
        require(unit == probe.RECEIVER or not service['DropInPaths'], f'{unit} has a drop-in')
        if running or unit == probe.HELPER:
            require(service['ActiveState'] == 'active', f"{unit} is {service['ActiveState']}, not active")
            require(service['running_sha256'] == package['programs'][executable[1:]],
                    f"{unit} does not run package {name}'s program")
            require(service['logged'], f'{unit} logged nothing')
    require(not running or seen['receiver_introspected'], 'the receiver does not answer on the session bus')


def presented(paths: object, packages: dict) -> None:
    require(isinstance(paths, list) and bool(paths), 'the result names no video path')
    require(packages['gpu'] or not any(str(path).startswith('gpu_') for path in paths),
            'the result used a GPU path, but package B was built without the GPU backend')


def judge_live(receipt: dict, finished: str, seconds: float) -> None:
    """The phone run lies wholly between the upgrade and the rollback."""
    try:
        end = datetime.fromisoformat(finished).timestamp()
    except ValueError as error:
        raise EvidenceError('the result has no finish time') from error
    require(end - seconds > moment(receipt['upgraded']['deploy']['run']), 'the run started before the upgrade')
    if 'rolled-back' in receipt:
        require(end < moment(receipt['rolled-back']['deploy']['run']), 'the run ended after the rollback')


def smoke_gate(smoke: dict) -> str:
    """The drive smoke's own soak gate: a full, plain run with proven links. Hashes and dates are judged here.

    It needs the raw result, which names the phone, so its answer goes into the receipt.
    """
    binaries = smoke.get('binaries') or {}
    setup = (smoke.get('video_setup') or {}).get('name')
    try:
        finished = datetime.fromisoformat(smoke['finished_utc'])
    except (KeyError, TypeError, ValueError):
        return 'the result has no finish time'
    reason, detail = aa_drive_smoke.check_record(
        smoke, receiver_sha256=(binaries.get('receiver') or {}).get('sha256'),
        display_sha256=(binaries.get('display') or {}).get('sha256'), phone_serial=smoke.get('phone_serial'),
        now=finished, transport_name=smoke.get('transport'),
        phone_id=smoke.get('phone_id'), ap_channel=smoke.get('ap_channel'), ap_interface=smoke.get('ap_interface'),
        setup_name=setup if setup in aa_video_setup.SETUPS else aa_video_setup.DEFAULT)
    return f'{reason}: {detail}' if reason else 'PASS'


def judge_smoke(receipt: dict, transport: str) -> None:
    smoke, installed = receipt[transport + '-smoke'], receipt['packages']['B']['programs']
    require(smoke['transport'] == transport and smoke['verdict'] == 'PASS', f'this is not a {transport} PASS')
    require(smoke['gate'] == 'PASS', smoke['gate'])
    require(smoke['receiver_sha256'] == installed[f'usr/bin/aa-{transport}-receiver']
            and smoke['display_sha256'] == installed['usr/bin/' + DISPLAY], "the smoke ran other programs than package B's")
    presented(smoke['presented_paths'], receipt['packages'])
    judge_live(receipt, smoke['finished_utc'], smoke['duration_s'])


def judge_recovery(receipt: dict) -> None:
    result, installed = Document(receipt['recovery']), receipt['packages']['B']['programs']
    recovery(result)
    require(result.text('receiver_sha256') == installed['usr/bin/aa-wired-receiver']
            and result.text('display_sha256') == installed['usr/bin/' + DISPLAY],
            "the recovery run used other programs than package B's")
    judge_live(receipt, result.text('finished_utc'), result.number('wall_ms') / 1000)


def judge_rollback(receipt: dict) -> None:
    judge_installed(receipt, 'rolled-back', 'A', 'upgraded')
    seen = receipt['rolled-back']
    shown = seen['projection'] or {}
    require(bool(shown.get('projecting') and shown.get('owned_by_service') and shown.get('resumed_epoch')),
            'the display did not draw new pictures from the restarted service')
    elapsed = shown['resumed_epoch'] - moment(seen['deploy']['run'])
    require(0 < elapsed < ROLLBACK_LIMIT_S, f'pictures were back {elapsed:.0f} s after the rollback began')


def judge_final(receipt: dict) -> None:
    def state(step: str) -> list[tuple[str, str]]:
        return [(service['ActiveState'], service['UnitFileState']) for service in receipt[step]['services'].values()]
    active = receipt['before']['services'][probe.RECEIVER]['ActiveState'] == 'active'
    judge_installed(receipt, 'final', 'B', 'rolled-back', running=active)
    require(state('final') == state('before'), 'the services are not as they were before the session')


def judge_soak(receipt: dict, transport: str, manifest: Path) -> None:
    """The long runs used this build. They ran before the install, from the build tree."""
    SOAKS[transport](manifest)
    packages, before = receipt['packages'], receipt['before']
    document = load(manifest)
    ran = document.child('provenance')
    ran.equal('source_digest', packages['source_digest'])
    ran.equal('configuration_digest', before['config_digest'])
    versions = ran.child('dependency_versions')
    versions.equal('source_commit', packages['commit'])
    versions.equal(probe.PACKAGE + '.sha256', packages['B']['sha256'])
    units = {unit['name']: unit['digest'] for unit in ran.array('service_definitions')}
    require(units == packages['B']['units'], "the soak ran with other service units than package B's")
    runs = document if transport == 'wired' else document.child('performance')
    for stage in ('perf_30m', 'soak_2h'):
        reference = runs.child(stage) if transport == 'wired' else runs.child(stage).child('result')
        result = load(manifest.parent / reference.text('path'))
        binaries = result.child('build').child('binaries')
        for role, name in (('receiver', f'aa-{transport}-receiver'), ('display', DISPLAY)):
            measured = binaries.child(role).text('sha256')
            require(measured in (packages['build'][name], packages['B']['programs']['usr/bin/' + name]),
                    f'{stage}: the {role} that ran is not from the proven build')
        presented(result.child('video_setup').get('presented_paths'), packages)


Judge = Callable[[dict], None]
# Each step: its name, the files it needs, its judge, and the runbook section that does or repeats it.
STEPS: tuple[tuple[str, tuple[str, ...], Judge, int], ...] = (
    ('before', ('packages', 'before'), judge_before, 2),
    ('installed', ('packages', 'before', 'installed'),
     lambda all: judge_installed(all, 'installed', 'A', 'before'), 5),
    ('upgraded', ('packages', 'before', 'installed', 'upgraded'),
     lambda all: judge_installed(all, 'upgraded', 'B', 'installed'), 5),
    ('wired-smoke', ('packages', 'upgraded', 'wired-smoke'), lambda all: judge_smoke(all, 'wired'), 6),
    ('wireless-smoke', ('packages', 'upgraded', 'wireless-smoke'), lambda all: judge_smoke(all, 'wireless'), 6),
    ('recovery', ('packages', 'upgraded', 'recovery'), judge_recovery, 6),
    ('rolled-back', ('packages', 'before', 'upgraded', 'rolled-back'), judge_rollback, 7),
    ('final', ('packages', 'before', 'rolled-back', 'final'), judge_final, 8),
)
PARTS = ('packages', *(step[0] for step in STEPS))


def judge(receipt: dict, manifests: dict[str, Path]) -> list[tuple[str, str]]:
    """Every step with '' when it passes, or else the reason."""
    steps = [*((name, needs, check) for name, needs, check, _ in STEPS),
             *((transport + '-soak', ('packages', 'before'),
                lambda all, transport=transport: judge_soak(all, transport, manifests[transport]))
               for transport in SOAKS)]
    results = []
    for name, needs, check in steps:
        missing = [part for part in needs if part not in receipt]
        try:
            require(not missing, f"not done yet (no {', '.join(missing)})")
            check(receipt)
            results.append((name, ''))
        except (EvidenceError, OSError) as error:
            results.append((name, str(error)))
        except (KeyError, TypeError, ValueError, AttributeError) as error:
            results.append((name, f'the file is damaged or from another tool version ({type(error).__name__} {error})'))
    return results


# --- session and check -----------------------------------------------------

def read_session(folder: Path) -> dict:
    """The session's files. Only the fields that are judged go into the public receipt."""
    receipt = {part: load(folder / f'{part}.json').values
               for part in PARTS if (folder / f'{part}.json').is_file()}
    for transport in SOAKS:
        path = folder / transport / 'result.json'
        if path.is_file():
            smoke = load(path).values
            binaries = smoke.get('binaries') or {}
            receipt[transport + '-smoke'] = {
                **{key: smoke.get(key) for key in ('transport', 'verdict', 'finished_utc', 'duration_s')},
                **{role + '_sha256': (binaries.get(role) or {}).get('sha256') for role in ('receiver', 'display')},
                'gate': smoke_gate(smoke), 'presented_paths': (smoke.get('video_setup') or {}).get('presented_paths')}
    return receipt


def shorten(receipt: dict) -> list[str]:
    """Replace each infotainment file list by its digest; return the names that changed."""
    lists = [seen['infotainment'] for seen in receipt.values() if 'infotainment' in seen]
    changed = {name for files in lists for name in {**lists[0], **files} if lists[0].get(name) != files.get(name)}
    for seen in receipt.values():
        if 'infotainment' in seen:
            seen['infotainment'] = {'HEAD': seen['infotainment']['HEAD'], 'files': probe.digest(seen['infotainment'])}
    return sorted(changed)


def siblings(manifest: Path) -> dict[str, Path]:
    return {transport: manifest.parent / f'{transport}.json' for transport in SOAKS}


def check(manifest: Path, manifests: dict[str, Path] | None = None) -> str:
    """Judge a receipt; return the commit that it qualifies."""
    receipt = load(manifest).values
    require(receipt.get('schema') == SCHEMA and receipt.get('result') == 'PASS', 'this is not a passing receipt')
    failed = [f'{name}: {reason}' for name, reason in judge(receipt, manifests or siblings(manifest)) if reason]
    require(not failed, '; '.join(failed))
    return receipt['packages']['commit']


def session(folder: Path, manifest: Path, write: bool) -> bool:
    receipt = read_session(folder)
    changed = shorten(receipt)
    if changed:
        print('Changed in the infotainment checkout during the session:', *changed, sep='\n  ')
    results = judge(receipt, siblings(manifest))
    sections = {name: section for name, _, _, section in STEPS}
    for name, reason in results:
        print(f'{name:15}', 'PASS' if not reason else f'-- {reason}\n{"":15} runbook section {sections.get(name, 4)}')
    if any(reason for _, reason in results):
        print('Not complete. Repeat only the steps marked "--".')
        return False
    receipt = {'schema': SCHEMA, 'result': 'PASS', **receipt}
    check_json_values(receipt)
    if write:
        manifest.write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
        print('Wrote', manifest)
    return True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    proof = commands.add_parser('prove', help='tie the kept build tree to package B, before any install')
    proof.add_argument('package_a', type=Path)
    proof.add_argument('package_b', type=Path)
    proof.add_argument('--build-dir', type=Path, required=True)
    proof.add_argument('--session', type=Path, required=True, help='folder that holds before.json')
    live = commands.add_parser('session', help='judge the files of a session')
    live.add_argument('folder', type=Path)
    live.add_argument('--manifest', type=Path, default=ROOT / 'docs/qualification/installed.json')
    live.add_argument('--write', action='store_true', help='write the receipt when every step passes')
    commands.add_parser('check', help='judge a receipt').add_argument('manifest', type=Path)
    args = parser.parse_args()
    try:
        if args.command == 'prove':
            packages = prove(args.package_a, args.package_b, args.build_dir)
            before = load(args.session / 'before.json').values
            judge_before({'packages': packages, 'before': before})
            for name, value in (('packages', packages), ('provenance', soak_provenance(packages, before))):
                (args.session / f'{name}.json').write_text(json.dumps(value, indent=2) + '\n', encoding='utf-8')
        elif args.command == 'session' and not session(args.folder, args.manifest, args.write):
            return 1
        elif args.command == 'check':
            check(args.manifest)
    except (EvidenceError, OSError, KeyError, TypeError, ValueError) as error:
        print(f'installed-check: FAIL {error}', file=sys.stderr)
        return 1
    print('installed-check: PASS')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
