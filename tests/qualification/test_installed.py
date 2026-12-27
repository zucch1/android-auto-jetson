# SPDX-License-Identifier: GPL-3.0-or-later
"""The installed-package checker and probe, on synthetic files and small real packages."""
from __future__ import annotations

import contextlib
import io
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from collections.abc import Callable
from unittest import mock

from fixture import ROOT, binding, write
import aa_build_guard as guard
import check_installed as installed
import installed_probe as probe
from common import EvidenceError
from installed_fixture import A, B, INITIAL, make_session, session


class SessionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        made = tempfile.TemporaryDirectory(prefix='installed-session-')
        cls.addClassCleanup(made.cleanup)
        cls.source = Path(made.name)
        make_session(cls.source / 'session', {name: cls.source / name for name in installed.SOAKS})

    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory(prefix='installed-case-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        shutil.copytree(self.source, self.root, dirs_exist_ok=True)
        self.folder = self.root / 'session'
        self.manifests = {name: self.root / name / f'{name}.json' for name in installed.SOAKS}

    def judge(self) -> dict[str, str]:
        """The failing steps and their reasons."""
        receipt = installed.read_session(self.folder)
        installed.shorten(receipt)
        return {name: reason for name, reason in installed.judge(receipt, self.manifests) if reason}

    def change(self, name: str, edit: Callable[[dict], object]) -> None:
        path = self.folder / name
        value = json.loads(path.read_text())
        edit(value)
        write(path, value)

    def test_full_session_writes_a_receipt_that_passes_again(self) -> None:
        self.assertEqual(self.judge(), {})
        manifest = self.root / 'installed.json'
        with mock.patch.object(installed, 'siblings', lambda _: self.manifests), \
                contextlib.redirect_stdout(io.StringIO()) as shown:
            self.assertTrue(installed.session(self.folder, manifest, True))
        self.assertNotIn('--', shown.getvalue())
        self.assertEqual(installed.check(manifest, self.manifests), '1' * 40)
        self.assertNotIn('TESTPHONE01', manifest.read_text())
        self.assertNotIn('main.qml', manifest.read_text())
        receipt = json.loads(manifest.read_text())
        receipt['final']['version'] = A
        write(manifest, receipt)
        with self.assertRaisesRegex(EvidenceError, '^final: '):
            installed.check(manifest, self.manifests)

    def test_unfinished_session_says_what_is_left_and_writes_nothing(self) -> None:
        for name in ('rolled-back.json', 'final.json'):
            (self.folder / name).unlink()
        self.assertEqual(set(self.judge()), {'rolled-back', 'final'})
        with mock.patch.object(installed, 'siblings', lambda _: self.manifests), \
                contextlib.redirect_stdout(io.StringIO()) as shown:
            self.assertFalse(installed.session(self.folder, self.root / 'installed.json', True))
        self.assertIn('runbook section 7', shown.getvalue())
        self.assertFalse((self.root / 'installed.json').exists())

    def test_each_false_pass_is_rejected_at_its_own_step(self) -> None:
        other = '7' * 64
        cases: tuple[tuple[str, str, str, Callable[[dict], object]], ...] = (
            # Before anything is installed.
            ('before', 'before.json', 'older than the installed', lambda d: (
                d.update(version='0.0.0+git185.gdddddddddddd'), d['deploy'].update(version='0.0.0+git185.gdddddddddddd'))),
            ('before', 'before.json', 'drop-in', lambda d: d.update(credential='a drop-in changes other settings')),
            ('before', 'before.json', 'journald', lambda d: d['journald'].update(SystemMaxUse='200M')),
            ('before', 'before.json', 'FIX the helper pin', lambda d: d.update(receiver_pin=other)),
            # Another package, program, unit or order.
            ('upgraded', 'upgraded.json', 'not package B', lambda d: d.update(files_digest=other)),
            ('upgraded', 'upgraded.json', 'another file', lambda d: d['deploy'].update(package_sha256=other)),
            ('upgraded', 'upgraded.json', 'nothing was deployed', lambda d: d['deploy'].update(run='20260110T005959Z-3-deploy')),
            ('upgraded', 'upgraded.json', 'FIX the receiver service',
             lambda d: d['services'][probe.RECEIVER].update(running_sha256=other)),
            ('upgraded', 'upgraded.json', 'packaged unit', lambda d: d['services'][probe.HELPER].update(LimitCORE='infinity')),
            ('upgraded', 'upgraded.json', 'is activating, not active',
             lambda d: d['services'][probe.RECEIVER].update(ActiveState='activating')),
            ('rolled-back', 'rolled-back.json', 'is deactivating, not active',
             lambda d: d['services'][probe.RECEIVER].update(ActiveState='deactivating')),
            ('installed', 'installed.json', 'infotainment', lambda d: d['infotainment'].update({'main.qml': other})),
            # Smokes and recovery.
            ('wired-smoke', 'wired/result.json', 'other programs', lambda d: d['binaries']['receiver'].update(sha256=other)),
            ('wired-smoke', 'wired/result.json', 'drive_smoke_hash_failed', lambda d: d.pop('binaries')),
            ('wired-smoke', 'wired/result.json', 'before the upgrade', lambda d: d.update(finished_utc='2026-01-10T02:09:00+00:00')),
            ('wireless-smoke', 'wireless/result.json', 'after the rollback', lambda d: d.update(finished_utc='2026-01-10T04:09:00+00:00')),
            ('wireless-smoke', 'wireless/result.json', 'not a wireless PASS', lambda d: d.update(verdict='FAIL')),
            ('wired-smoke', 'wired/result.json', 'no finish time', lambda d: d.pop('finished_utc')),
            ('wired-smoke', 'wired/result.json', 'drive_smoke_short', lambda d: d.update(duration_s=60)),
            ('wired-smoke', 'wired/result.json', 'drive_smoke_instrumented',
             lambda d: d.update(instrumentation={'video_pacing': True})),
            ('wired-smoke', 'wired/result.json', 'drive_smoke_profile', lambda d: d.update(video_profiles='800x480@30:h264')),
            ('wired-smoke', 'wired/result.json', 'display_exit 1', lambda d: d.update(display_exit=1)),
            ('wireless-smoke', 'wireless/result.json', 'link_unproven', lambda d: d['link'].update(adb_bound_after=False)),
            ('recovery', 'recovery.json', 'other programs', lambda d: d.update(display_sha256=other)),
            ('recovery', 'recovery.json', 'MISSING_FIELD:finished_utc', lambda d: d.pop('finished_utc')),
            ('recovery', 'recovery.json', 'before the upgrade', lambda d: d.update(finished_utc='2026-01-10T02:01:00+00:00')),
            # Rollback and the end of the session.
            ('rolled-back', 'rolled-back.json', '61 s', lambda d: d['projection'].update(
                resumed_epoch=installed.moment('20260110T040101Z'))),
            ('rolled-back', 'rolled-back.json', 'no.* new pictures', lambda d: d['projection'].update(resumed_epoch=None)),
            ('rolled-back', 'rolled-back.json', 'no.* new pictures', lambda d: d.update(projection=None)),
            ('final', 'final.json', 'FIX the helper pin', lambda d: d.update(receiver_pin=other)),
            ('final', 'final.json', 'not as they were', lambda d: d['services'][probe.RECEIVER].update(UnitFileState='disabled')),
            ('final', 'final.json', 'nothing was deployed', lambda d: d['deploy'].update(run='20260110T020000Z-3-deploy')),
        )
        for step, name, reason, edit in cases:
            with self.subTest(step=step, reason=reason):
                original = (self.folder / name).read_bytes()
                self.change(name, edit)
                failed = self.judge()
                (self.folder / name).write_bytes(original)
                self.assertRegex(failed.get(step, 'PASSED'), reason)

    def test_gpu_path_needs_a_gpu_package(self) -> None:
        self.change('packages.json', lambda d: d.update(gpu=False))
        failed = self.judge()
        self.assertEqual(set(failed), {'wired-smoke', 'wireless-smoke', 'wired-soak', 'wireless-soak'})
        self.assertTrue(all('without the GPU backend' in reason for reason in failed.values()))

    def test_soaks_of_another_build_commit_or_package_are_rejected(self) -> None:
        def edit_run(edit: Callable[[dict], object]) -> None:
            manifest = json.loads(self.manifests['wired'].read_text())
            path = self.root / 'wired' / manifest['soak_2h']['path']
            result = json.loads(path.read_text())
            edit(result['build']['binaries'])
            write(path, result)
            write(self.manifests['wired'], {**manifest, 'soak_2h': binding(path)})

        edit_run(lambda binaries: binaries['receiver'].pop('sha256'))
        self.assertIn('MISSING_FIELD:sha256', self.judge()['wired-soak'])
        edit_run(lambda binaries: binaries['receiver'].update(sha256='7' * 64))
        self.assertIn('soak_2h: the receiver', self.judge()['wired-soak'])
        for edit in (lambda d: d.update(commit='2' * 40), lambda d: d['B'].update(sha256='7' * 64),
                     lambda d: d['B']['units'].update({probe.HELPER: '7' * 64})):
            original = (self.folder / 'packages.json').read_bytes()
            self.change('packages.json', edit)
            self.assertIn('wireless-soak', self.judge())
            (self.folder / 'packages.json').write_bytes(original)


class ProveTests(unittest.TestCase):
    """prove() on real packages; only git, ninja and cmake are stood in for."""

    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory(prefix='installed-prove-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.build = self.root / 'build'
        self.build.mkdir()
        for name in ('aa-wired-receiver', 'aa-wireless-receiver', installed.DISPLAY):
            (self.build / name).write_bytes(b'\x7fELF unstripped ' + name.encode())
        self.cache('ON')
        self.a, self.b = self.package('A', A), self.package('B', B)
        self.staged = self.root / 'B'
        self.pending = 'ninja: no work to do.'

    def cache(self, gpu: str, build_type: str = 'Release', source: Path = ROOT) -> None:
        (self.build / 'CMakeCache.txt').write_text(
            f'CMAKE_HOME_DIRECTORY:INTERNAL={source}\nCMAKE_BUILD_TYPE:STRING={build_type}\nAA_ENABLE_GPU_V4L2:BOOL={gpu}\n')

    def package(self, mark: str, version: str) -> Path:
        tree = self.root / mark
        names = [f'usr/bin/{name}' for name in ('aa-wired-receiver', 'aa-wireless-receiver', installed.DISPLAY)]
        for name in (*names, 'usr/lib/android-auto-receiver/libaasdk.so.0', *(p[1:] for p in installed.UNITS.values())):
            (tree / name).parent.mkdir(parents=True, exist_ok=True)
            (tree / name).write_bytes((b'' if 'systemd' in name else b'\x7fELF ') + f'{mark} {name}'.encode())
        (tree / 'DEBIAN').mkdir()
        (tree / 'DEBIAN/control').write_text(
            f'Package: {probe.PACKAGE}\nVersion: {version}\nArchitecture: arm64\nMaintainer: test\n'
            f'Description: test\nX-AA-Source-Commit: {"1" * 40}\n')
        deb = self.root / f'{mark}.deb'
        subprocess.run(['dpkg-deb', '--root-owner-group', '--build', tree, deb], check=True, capture_output=True)
        return deb

    def prove(self, machine: str = 'aarch64') -> dict:
        real, run = installed.output, subprocess.run

        def output(*command: object) -> str:
            if command[0] == 'git':
                return '1' * 40 if 'rev-parse' in command else ''
            return self.pending if command[0] == 'ninja' else real(*command)

        def cmake(command: list, **options: object) -> subprocess.CompletedProcess:
            if command[0] != 'cmake':
                return run(command, **options)
            stage = Path(options['env']['DESTDIR'])
            shutil.copytree(self.staged, stage, ignore=shutil.ignore_patterns('DEBIAN', 'systemd'))
            library = stage / 'usr/lib/android-auto-receiver/libaasdk.so.0'
            library.rename(library.with_name('libaasdk.so.0.0'))
            library.symlink_to('libaasdk.so.0.0')
            return subprocess.CompletedProcess(command, 0, '', '')

        with mock.patch.object(installed.platform, 'machine', lambda: machine), \
                mock.patch.object(installed, 'output', output), mock.patch.object(installed.subprocess, 'run', cmake):
            return installed.prove(self.a, self.b, self.build)

    def test_proof_records_what_ran_and_what_is_packaged(self) -> None:
        proven = self.prove()
        self.assertEqual((proven['commit'], proven['gpu'], proven['B']['version']), ('1' * 40, True, B))
        self.assertNotEqual(proven['build']['aa-wired-receiver'], proven['B']['programs']['usr/bin/aa-wired-receiver'])
        self.cache('OFF')
        self.assertFalse(self.prove()['gpu'])
        # The digest is the one that the probe computes from the installed files.
        names = [str(path.relative_to(self.root / 'B')) for path in (self.root / 'B/usr').rglob('*')]
        self.assertEqual(proven['B']['files_digest'], probe.digest(probe.file_hashes(self.root / 'B', names)))

    def test_proof_refuses_x86_a_debug_or_stale_tree_and_other_files(self) -> None:
        with self.assertRaisesRegex(EvidenceError, 'on the Jetson'):
            self.prove('x86_64')
        self.pending = '[1/2] Building CXX object x.o'
        with self.assertRaisesRegex(EvidenceError, 'older than its sources'):
            self.prove()
        self.pending = 'ninja: no work to do.'
        (self.root / 'other').mkdir()
        self.staged = shutil.copytree(self.root / 'B', self.root / 'other/B')
        (self.staged / 'usr/bin/aa-wired-receiver').write_bytes(b'\x7fELF not stripped')
        with self.assertRaisesRegex(EvidenceError, 'does not give the files'):
            self.prove()
        self.cache('ON', source=self.root)
        with self.assertRaisesRegex(EvidenceError, 'not from this checkout'):
            self.prove()
        self.cache('ON', 'Debug')
        with self.assertRaisesRegex(EvidenceError, 'not a Release build'):
            self.prove()

    def test_the_kept_stage_with_the_cache_is_a_build_directory(self) -> None:
        """The installed smokes pass the stage as --build-dir and launch /usr/bin."""
        stage, usr = self.root / 'B', self.root / 'installed'
        shutil.copytree(stage / 'usr/bin', usr)
        launched = {'receiver': str(usr / 'aa-wired-receiver'), 'display': str(usr / installed.DISPLAY)}
        for path in (*usr.iterdir(), *(stage / 'usr/bin').iterdir()):
            path.chmod(0o755)
        shutil.copy(self.build / 'CMakeCache.txt', stage)
        guard.require_optimized_build(stage)
        records = guard.verify_launched_binaries(stage, launched)
        self.assertEqual({record['verified'] for record in records.values()}, {'identical_copy'})
        self.assertEqual(records['receiver']['sha256'], probe.file_hashes(usr, ['aa-wired-receiver'])['aa-wired-receiver'])
        with self.assertRaises(guard.BuildDirMismatchError):
            guard.verify_launched_binaries(self.build, launched)


class ProbeTests(unittest.TestCase):
    def test_every_bad_state_names_its_repair_command(self) -> None:
        files = session()
        self.assertFalse([line for line in probe.describe(files['before.json']) if 'FIX' in line])
        for edit, command in (
            (lambda d: d.update(version=''), 'dpkg --configure -a'),
            (lambda d: d['deploy'].update(version=INITIAL), '--adopt-installed'),
            (lambda d: d.update(receiver_pin='7' * 64), 'sudo tee /etc/android-auto-receiver/receiver.sha256'),
            (lambda d: d['services'][probe.HELPER].update(ActiveState='failed'), 'systemctl restart aa-system-helper'),
            (lambda d: d['services'][probe.RECEIVER].update(ActiveState='failed'), probe.RESTART),
        ):
            seen = json.loads(json.dumps(files['upgraded.json']))
            edit(seen)
            self.assertIn(command, '\n'.join(line for line in probe.describe(seen) if 'FIX' in line))

    def test_a_refused_or_retried_rollback_does_not_restart_the_clock(self) -> None:
        def runs(*names: str) -> list[str]:
            """Every run leaves a folder; a name ending in + also changed the package."""
            return [entry for name in names for entry in
                    ([name[:-1], name[:-1] + '/dpkg-query-after.txt'] if name.endswith('+') else [name, name + '/before.txt'])]
        deploy, first, second = '20260110T020000Z-3-deploy+', '20260110T040000Z-5-rollback', '20260110T040130Z-6-rollback'
        self.assertEqual(probe.last_run(runs(deploy, first + '+', second)), first)
        self.assertEqual(probe.last_run(runs(deploy, first, second + '+')), first)
        self.assertEqual(probe.last_run(runs(deploy, first + '+', '20260110T040100Z-7-deploy+', second + '+')), second)
        self.assertEqual(probe.last_run(runs(deploy, '20260110T030000Z-4-deploy', '20260110T030100Z-9-adopt+')), deploy[:-1])
        self.assertEqual(probe.last_run(runs(first)), '')

    def test_projection_is_back_only_after_several_new_pictures(self) -> None:
        def log(*stamps: int) -> str:
            return ''.join(f'{{"event":"video_presented","completed_ns":{stamp}}}\n' for stamp in stamps)
        old, new = range(1, 50), range(101, 101 + probe.PICTURES)
        self.assertIsNone(probe.resumed(log(*old), 100))
        self.assertIsNone(probe.resumed(log(*old, *new[1:]), 100))
        self.assertEqual(probe.resumed(log(*old, *new) + '{"event":"video_presented","comp', 100), new[-1])

    def test_credential_drop_in(self) -> None:
        with tempfile.TemporaryDirectory(prefix='installed-key-') as scratch:
            key, drop_in = Path(scratch, 'hu.pem'), Path(scratch, 'key.conf')
            key.write_text('TESTONLY')
            key.chmod(0o600)

            def state(text: str, environment: str) -> str:
                drop_in.write_text(text)
                with mock.patch.object(probe, 'run', lambda *_: f'DropInPaths={drop_in}\nEnvironment={environment}'):
                    return probe.credential()
            good = f'[Service]\nEnvironment=HU_KEY_PATH={key}\n'
            self.assertEqual(state(good, f'HU_KEY_PATH={key}'), 'ok')
            self.assertIn('other settings', state(good + 'ExecStart=/bin/true\n', f'HU_KEY_PATH={key}'))
            self.assertIn('one variable', state('', ''))
            key.chmod(0o644)
            self.assertIn('0600', state(good, f'HU_KEY_PATH={key}'))
            key.unlink()
            missing = state(good, f'HU_KEY_PATH={key}')
            self.assertIn('missing', missing)
            self.assertNotIn(str(key), missing)

    def test_cli_refuses_without_sudo_and_changes_nothing(self) -> None:
        with tempfile.TemporaryDirectory(prefix='installed-probe-') as scratch:
            fake = Path(scratch, 'sudo')
            fake.write_text('#!/bin/sh\nexit 1\n')
            fake.chmod(0o755)
            result = subprocess.run(
                [shutil.which('python3'), '-B', ROOT / 'tools/qualification/installed_probe.py', '--out', f'{scratch}/x.json'],
                env={'PATH': f'{scratch}:/usr/bin:/bin'}, capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 1)
            self.assertIn('Nothing was changed', result.stderr)
            self.assertFalse(Path(scratch, 'x.json').exists())


if __name__ == '__main__':
    unittest.main()
