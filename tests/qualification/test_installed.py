# SPDX-License-Identifier: GPL-3.0-or-later
"""Hermetic tests. All target and deploy operations are replaced with fakes."""
import copy
import io
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/qualification'))
import check_installed as checker
from common import Document, EvidenceError, load
import fixture
from installed_fixture import (
    BUILD_BINS, PACKAGED_FILES, make_host_state, make_probe, make_projection, receipt,
)
import installed_probe as probe
import run_installed as driver
import test_wireless


def _stage_relocated_exports(paths: dict[str, Path], root: Path) -> dict[str, Path]:
    relocated = {}
    for mode, path in paths.items():
        shutil.copytree(path.parent, root / mode)
        data = json.loads(path.read_text())

        def relocate(obj):
            if isinstance(obj, dict):
                if set(obj) == {'path', 'sha256'}:
                    obj['path'] = mode + '/' + obj['path']
                for item in obj.values():
                    relocate(item)
        relocate(data)
        target = root / path.name
        target.write_text(json.dumps(data))
        relocated[mode] = target
    return relocated


class InstalledTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.root = Path(temp.name)
        cls.paths = {mode: cls.root / mode / f'{mode}.json' for mode in checker.MODES}
        for path in cls.paths.values():
            path.parent.mkdir()
        fixture.make_package(cls.paths['wired'].parent)
        test_wireless.make_package(cls.paths['wireless'].parent)
        cls.good = receipt(cls.paths)

    def test_bound_exports(self):
        path = self.root / 'installed.json'
        path.write_text(json.dumps(self.good))
        checker.check(path, self.paths, expected_commit='1' * 40)
        with self.assertRaises(EvidenceError):
            checker.check(path, self.paths, expected_commit='2' * 40)
        path.write_text('{"result":"PASS","result":"PASS"}')
        with self.assertRaises(EvidenceError):
            checker.check(path, self.paths)
        path.unlink()

    def test_incomplete_and_inconsistent(self):
        # Covers review items #1, #3, #10 (no bogus 1 ns timings, no all-zero digests,
        # derived checks from probe observations, rollback total time < 60 s).
        for keys, value in [
            (('result',), 'PENDING'),
            (('steps', 'install', 'elapsed_ns'), 1),
            (('steps', 'install', 'elapsed_ns'), True),
            (('steps', 'rollback', 'package_elapsed_ns'), 1),
            (('steps', 'rollback', 'total_elapsed_ns'), 60_000_000_000),
            (('steps', 'rollback', 'total_elapsed_ns'), 3_000_000_000),  # < package_elapsed_ns
            (('steps', 'rollback', 'version'), '2'),
            (('steps', 'rollback', 'package_digest'), 'e' * 64),
            (('steps', 'rollback', 'projection', 'profile_status'), 'awaiting_phone'),
            (('steps', 'rollback', 'projection', 'owner_exe'), '/tmp/fake-receiver'),
            (('steps', 'rollback', 'projection', 'log_seen'), False),
            (('steps', 'upgrade', 'version'), '1'),
            (('steps', 'upgrade', 'adopt_verified'), False),
            (('steps', 'upgrade', 'probe', 'dbus', 'helper_name_owned'), False),
            (('steps', 'upgrade', 'probe', 'journald', 'active'), False),
            (('steps', 'upgrade', 'probe', 'services', 'aa-system-helper.service', 'limit_core'), 'unlimited'),
            (('steps', 'upgrade', 'probe', 'services', 'aa-receiver.service', 'file_sha256'), '1' * 64),
            (('inventory', 'before'), '0' * 64),
            (('inventory', 'after_phone'), '1' * 64),
            (('runtime', 'source_commit'), '0' * 40),
            (('runtime', 'services', 'aa-receiver.service'), '1' * 64),
            (('runtime', 'build_options', 'CMAKE_BUILD_TYPE'), 'Debug'),
            (('runtime', 'build_options', 'AA_ENABLE_ASAN'), 'ON'),
            (('runtime', 'build_options', 'AA_ENABLE_TEST_HELPER_BUS'), 'ON'),
            (('runtime', 'build_options', 'AA_ENABLE_DEB_PACKAGE'), 'OFF'),
            (('runtime', 'build_options', 'AA_ENABLE_GPU_V4L2'), 'maybe'),
            (('build_equivalence', 'strip_install_verified'), False),
            (('build_equivalence', 'elf_hardening_failures'), ['usr/bin/aa-wired-receiver:pie']),
            (('installed_smokes', 'wired', 'receiver_sha256'), '1' * 64),
            (('final_state', 'services', 'aa-receiver.service', 'enabled'), 'enabled'),
            (('exports', 'wired'), '1' * 64),
            *((('runtime', key), '1' * 64) for key in checker.DIGESTS),
        ]:
            with self.subTest(keys=keys, value=value), self.assertRaises(EvidenceError):
                data = copy.deepcopy(self.good)
                node = data
                for key in keys[:-1]:
                    node = node[key]
                node[keys[-1]] = value
                checker.check_bindings(Document.parse(data), self.paths)

    def test_rejects_mismatched_binary_hashes_and_gpu_path_with_gpu_off(self):
        # Review item #1: soaks from another build or GPU path with GPU-off package must fail.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            paths = _stage_relocated_exports(self.paths, root)
            data = receipt(paths)
            checker.check_bindings(Document.parse(data), paths)

            # Mutate binary hash in wired export to a different build -> rejected.
            bad_wired = json.loads(paths['wired'].read_text())
            bad_wired['provenance']['dependency_versions']['aa-wired-receiver.sha256'] = '9' * 64
            paths['wired'].write_text(json.dumps(bad_wired))
            reasons = checker.differences(
                'wired', Document.parse(data['runtime']), load(paths['wired']),
                build_equivalence=Document.parse(data['build_equivalence']),
                manifest_path=paths['wired'],
            )
            self.assertIn('aa-wired-receiver.sha256', reasons)

        # GPU video path reported in perf result with GPU-off package -> rejected.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            paths = _stage_relocated_exports(self.paths, root)
            wired_doc = json.loads(paths['wired'].read_text())
            perf_path = root / wired_doc['perf_30m']['path']
            perf = json.loads(perf_path.read_text())
            perf['video_setup'] = {'presented_paths': ['gpu_zero_copy']}
            perf_path.write_text(json.dumps(perf))
            data = receipt(paths)
            reasons = checker.differences(
                'wired', Document.parse(data['runtime']), load(paths['wired']),
                build_equivalence=Document.parse(data['build_equivalence']),
                manifest_path=paths['wired'],
            )
            self.assertIn('gpu_video_path_with_gpu_off_package', reasons)
            # Accepted when the package was built with AA_ENABLE_GPU_V4L2=ON.
            data_gpu_on = copy.deepcopy(data)
            data_gpu_on['runtime']['build_options']['AA_ENABLE_GPU_V4L2'] = 'ON'
            reasons_on = checker.differences(
                'wired', Document.parse(data_gpu_on['runtime']), load(paths['wired']),
                build_equivalence=Document.parse(data_gpu_on['build_equivalence']),
                manifest_path=paths['wired'],
            )
            self.assertNotIn('gpu_video_path_with_gpu_off_package', reasons_on)

    def test_export_binding_ignores_prose_but_pins_artifacts(self):
        # Review item #9: editing limitations prose must not invalidate the binding.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            paths = _stage_relocated_exports(self.paths, root)
            before = checker.export_binding_digest('wired', paths['wired'])
            wired = json.loads(paths['wired'].read_text())
            wired['limitations'].append('Clarified wording only.')
            paths['wired'].write_text(json.dumps(wired))
            self.assertEqual(checker.export_binding_digest('wired', paths['wired']), before)
            wired['perf_30m']['sha256'] = '9' * 64
            paths['wired'].write_text(json.dumps(wired))
            self.assertNotEqual(checker.export_binding_digest('wired', paths['wired']), before)

    def test_build_options_accepts_gpu_on_and_off(self):
        for gpu in ('OFF', 'ON'):
            data = copy.deepcopy(self.good)
            data['runtime']['build_options']['AA_ENABLE_GPU_V4L2'] = gpu
            checker.check_bindings(Document.parse(data), self.paths)
        parsed = checker.parse_build_options(
            'AA_ENABLE_ASAN=OFF, AA_ENABLE_DEB_PACKAGE=ON, AA_ENABLE_GPU_V4L2=ON, '
            'AA_ENABLE_TEST_HELPER_BUS=OFF, CMAKE_BUILD_TYPE=Release'
        )
        self.assertEqual(parsed['AA_ENABLE_GPU_V4L2'], 'ON')
        for bad in ('', 'badtoken', 'CMAKE_BUILD_TYPE=Release, CMAKE_BUILD_TYPE=Release'):
            with self.assertRaises(EvidenceError):
                checker.parse_build_options(bad)

    def test_repo_pending_installed_manifest_and_privacy(self):
        docs_qual = Path(__file__).resolve().parents[2] / 'docs/qualification'
        checker.scan(docs_qual)
        with self.assertRaises(EvidenceError):
            checker.check(docs_qual / 'installed.json')

    def test_receiver_hu_key_path_dropin_policy(self):
        # Review item #4: allow HU_KEY_PATH-only drop-in, never return its value, reject others.
        with tempfile.TemporaryDirectory() as tmp:
            home = Path(tmp)
            dropin_dir = home / '.config/systemd/user/aa-receiver.service.d'
            dropin_dir.mkdir(parents=True)
            pem = home / '.config/android-auto-receiver/hu.pem'
            pem.parent.mkdir(parents=True)
            pem.write_text('placeholder')
            conf = dropin_dir / '10-hu-key.conf'
            conf.write_text('[Service]\nEnvironment=HU_KEY_PATH=%h/.config/android-auto-receiver/hu.pem\n')
            with patch.object(probe.Path, 'home', return_value=home):
                policy, path = probe.validate_receiver_dropins(str(conf))
                self.assertEqual(policy, 'hu_key_path_only')
                self.assertEqual(path, pem)
                creds = probe.check_credentials()
                self.assertEqual(creds, {'credential_dropin': 'hu_key_path_only', 'credential_readable': True})
                self.assertNotIn('hu.pem', json.dumps(creds))

                # Unreadable / missing PEM fails preflight.
                pem.unlink()
                with self.assertRaises(ValueError):
                    probe.check_credentials()

                # Disallowed directive (ExecStart) or extra env var fails.
                for bad_content in (
                    '[Service]\nExecStart=/bin/true\n',
                    '[Service]\nEnvironment=OTHER=1\n',
                    '[Unit]\nDescription=bad\n',
                ):
                    conf.write_text(bad_content)
                    with self.assertRaises(ValueError):
                        probe.validate_receiver_dropins(str(conf))

    def test_probe_and_projecting(self):
        # Review item #3: GetState projecting without phone or wrong owner must fail.
        props = dict(FragmentPath='/usr/lib/systemd/user/aa-receiver.service', DropInPaths='',
                     NeedDaemonReload='no', Restart='on-failure', LimitCORE='0',
                     LimitCORESoft='0', MainPID='10')
        helper_props = dict(props, FragmentPath='/usr/lib/systemd/system/aa-system-helper.service')
        state = {
            'helper_owned': 'b true',
            'introspect': 'org.custom.AndroidAutoReceiver1 .GetState .RegisterConsumer',
            'pin': 'd' * 64,
            'pkg': 'installed 0.0.0+git2.gabcdef',
            'journald': 'active',
        }
        retention_cfg = '[Journal]\n' + '\n'.join(f'{k}={v}' for k, v in probe.LIMITS.items())

        def fake(*cmd):
            if 'is-active' in cmd:
                return state['journald'] if 'systemd-journald' in cmd else 'active'
            if 'status' in cmd:
                return 'ok'
            if 'show' in cmd:
                current = props if probe.RECEIVER in cmd else helper_props
                return '\n'.join(f'{k}={v}' for k, v in current.items())
            if 'readlink' in cmd:
                return ('/usr/bin/aa-wireless-receiver'
                        if fake.last_unit == probe.RECEIVER
                        else '/usr/libexec/aa-system-helper')
            if 'journalctl' in cmd and '--disk-usage' in cmd:
                return 'Archived and active journals take up 10.0M.'
            if 'journalctl' in cmd:
                return '{"MESSAGE":"synthetic"}'
            if 'NameHasOwner' in cmd:
                return state['helper_owned']
            if 'introspect' in cmd:
                return state['introspect']
            if 'cat-config' in cmd:
                return retention_cfg
            if 'cat' in cmd:
                return state['pin']
            if 'dpkg-query' in cmd:
                return state['pkg']
            return 'd' * 64

        fake.last_unit = probe.HELPER
        orig_service = probe.service

        def track_service(name, executable):
            fake.last_unit = name
            return orig_service(name, executable)

        with patch.object(probe, 'run', fake), \
                patch.object(probe, 'service', track_service), \
                patch.object(probe.Path, 'read_bytes', return_value=b'NVIDIA Jetson Orin Nano\x00'), \
                patch.object(probe.os, 'uname', return_value=SimpleNamespace(machine='aarch64')):
            result = probe.probe()
            self.assertEqual(result['version'], '0.0.0+git2.gabcdef')
            self.assertEqual(set(result['services']), {probe.HELPER, probe.RECEIVER})
            for key, bad_val in (
                ('helper_owned', 'b false'),
                ('introspect', 'missing'),
                ('pin', '1' * 64),
                ('pkg', 'unpacked 0.0.0+git2.gabcdef'),
                ('journald', 'inactive'),
            ):
                with self.subTest(key=key), patch.dict(state, {key: bad_val}), self.assertRaises(ValueError):
                    probe.probe()

        # Projecting check: requires owner PID exe match, active phone session, and post-rollback log.
        proj_state = {
            'get_state': 'st "projecting" 1',
            'owner_pid': 'u 202',
            'owner_exe': '/usr/bin/aa-wireless-receiver',
            'owner_sha': '6' * 64,
            'file_sha': '6' * 64,
            'video_settings': json.dumps({
                'type': 'a{ss}',
                'data': [{
                    'projection': '1',
                    'profile.status': 'selected',
                    'effective.path': 'software',
                    'effective.profile': '1280x720@30:h264',
                }],
            }),
            'logs': '{"MESSAGE":"session active"}',
        }

        def fake_proj(*cmd):
            if 'GetState' in cmd:
                return proj_state['get_state']
            if 'GetConnectionUnixProcessID' in cmd:
                return proj_state['owner_pid']
            if 'readlink' in cmd:
                return proj_state['owner_exe']
            if 'sha256sum' in cmd:
                return (proj_state['owner_sha'] if '/proc/' in ' '.join(cmd) else proj_state['file_sha']) + '  x'
            if 'GetVideoSettings' in cmd:
                return proj_state['video_settings']
            if 'journalctl' in cmd:
                return proj_state['logs']
            return ''

        with patch.object(probe, 'run', fake_proj):
            obs = probe.projecting('/usr/bin/aa-wireless-receiver', 1700000000)
            self.assertEqual(obs['owner_pid'], 202)
            self.assertEqual(obs['profile_status'], 'selected')
            for key, bad_val in (
                ('get_state', 'st "idle" 0'),
                ('owner_exe', '/tmp/other-receiver'),
                ('owner_sha', '1' * 64),
                ('video_settings', json.dumps({'type': 'a{ss}', 'data': [
                    {'projection': '1', 'profile.status': 'awaiting_phone',
                     'effective.path': '', 'effective.profile': ''}
                ]})),
                ('logs', ''),
            ):
                with self.subTest(proj_key=key), patch.dict(proj_state, {key: bad_val}), \
                        self.assertRaises(ValueError):
                    probe.projecting('/usr/bin/aa-wireless-receiver', 1700000000)

    def test_safe_error_message_withholds_secrets(self):
        # Review item #7: show cause without secrets or phone identifiers.
        self.assertEqual(driver.safe_error_message(ValueError('journal limits')), 'ValueError: journal limits')
        leaked = driver.safe_error_message(ValueError('usb_serial=RF8X12345678'))
        self.assertIn('withheld', leaked)
        self.assertNotIn('RF8X12345678', leaked)
        cpe_clean = subprocess.CalledProcessError(1, ['aa_deploy.py'], stderr='preflight: disk full\n')
        self.assertIn('preflight: disk full', driver.safe_error_message(cpe_clean))
        cpe_secret = subprocess.CalledProcessError(1, ['aa_deploy.py'], stderr='password=supersecret\n')
        msg = driver.safe_error_message(cpe_secret)
        self.assertIn('withheld', msg)
        self.assertNotIn('supersecret', msg)

    def test_infotainment_diff_reports_changed_paths(self):
        # Review item #8: exact changed paths reported.
        before = {'head': 'abc', 'git_status': '', 'files': {'a.txt': '11', 'b.txt': '22'}}
        after = {'head': 'abc', 'git_status': ' M a.txt', 'files': {'a.txt': '99', 'b.txt': '22', 'c.txt': '33'}}
        self.assertEqual(driver.diff_infotainment(before, after), ['git-status', 'a.txt', 'c.txt'])

    def test_retention(self):
        config = '[Journal]\n' + '\n'.join(f'{k}={v}' for k, v in probe.LIMITS.items())
        probe.retention(config)
        for bad in ('', config.replace('[Journal]', '[Other]'), config + '\nSystemMaxUse=0'):
            with self.assertRaises(ValueError):
                probe.retention(bad)

    def test_driver_full_abort_resume_and_slow_rollback(self):
        # Covers review items #3, #5, #6, #7, #10, #11.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            _stage_relocated_exports(self.paths, root)
            result = root / 'installed.json'
            prov_path = root / 'prov.json'
            smokes_path = root / 'smokes.json'
            smokes_data = self.good['installed_smokes']
            smokes_path.write_text(json.dumps(smokes_data))

            runtime = self.good['runtime']
            build_eq = self.good['build_equivalence']
            pkg_a = dict(
                version='1', source_digest='a' * 64, source_commit='1' * 40,
                package_digest='1' * 64, packaged_files=dict(PACKAGED_FILES),
                elf_hardening_checked=sorted(PACKAGED_FILES), elf_hardening_failures=[],
                build_artifact_digest='b' * 64,
            )
            pkg_b = dict(
                version='2', source_digest='a' * 64, source_commit='1' * 40,
                package_digest='e' * 64, packaged_files=dict(PACKAGED_FILES),
                elf_hardening_checked=sorted(PACKAGED_FILES), elf_hardening_failures=[],
                build_artifact_digest='b' * 64, build_options=dict(runtime['build_options']),
            )
            inv_json = json.dumps({'status': 'present', 'head': '1' * 40, 'git_status': '', 'files': {'app.py': '2' * 64}})

            def make_remote(probe_seq):
                it = iter(probe_seq)

                def remote(label, script):
                    if label == 'credentials':
                        return json.dumps({'credential_dropin': 'hu_key_path_only', 'credential_readable': True})
                    if label == 'initial_state':
                        return json.dumps(make_host_state('0.0.0+git175.g6fce7b151054'))
                    if label == 'final_state':
                        return json.dumps(make_host_state('1'))
                    if label == 'inventory':
                        return inv_json
                    if label == 'probe':
                        return json.dumps(next(it))
                    if label == 'projection':
                        return json.dumps(make_projection(rx_sha='9' * 64))
                    return ''
                return remote

            # 1) Review item #6 & #5: missing smokes -> operator types 'abort' -> stops BEFORE rollback,
            #    leaves B installed, and --resume-from-candidate finishes the run!
            smokes_path.unlink()
            args = SimpleNamespace(
                target='fake-jetson', baseline=Path('a.deb'), candidate=Path('b.deb'),
                build_dir=root, confirm_jurisdiction='US', provenance=prov_path,
                installed_smokes=smokes_path, resume_from_candidate=False,
                ssh_opt=['-oConnectTimeout=10'],
            )
            probes_before_abort = [
                make_probe('1', rx_sha='9' * 64, helper_sha='a' * 64),
                make_probe('2'),
            ]
            ticks = iter([0, 5_000_000_000, 10_000_000_000, 15_000_000_000])
            tracker = {}
            with patch.object(driver, 'package', side_effect=[pkg_a, pkg_b]), \
                    patch.object(driver, 'prove_build_equivalence', return_value=build_eq), \
                    patch.object(driver.deploy, 'Runner') as runner, \
                    patch.object(driver.time, 'monotonic_ns', side_effect=ticks), \
                    patch('builtins.input', return_value='abort'), \
                    patch('subprocess.run') as command:
                runner.return_value.ssh.side_effect = make_remote(probes_before_abort)
                command.return_value.returncode = 0
                with self.assertRaises(EvidenceError) as ctx:
                    driver.qualify(args, result, state_tracker=tracker)
                self.assertEqual(ctx.exception.code, 'OPERATOR_ABORTED_BEFORE_ROLLBACK')
                self.assertEqual(tracker['phase'], 'phone_exports')
                # Confirmed: --rollback was NEVER called when aborted before rollback!
                self.assertFalse(any('--rollback' in call.args[0] for call in command.call_args_list))
                self.assertEqual(load(result).get('result'), 'PENDING')

            # Now write smokes and resume from candidate B!
            smokes_path.write_text(json.dumps(smokes_data))
            args_resume = SimpleNamespace(**{**vars(args), 'resume_from_candidate': True})
            probes_resume = [
                make_probe('2'),  # resume check
                make_probe('2'),  # post_phone drift check
                make_probe('1', rx_sha='9' * 64, helper_sha='a' * 64),  # rollback probe
            ]
            ticks_resume = iter([0, 4_000_000_000, 12_000_000_000])
            with patch.object(driver, 'package', side_effect=[pkg_a, pkg_b]), \
                    patch.object(driver, 'prove_build_equivalence', return_value=build_eq), \
                    patch.object(driver.deploy, 'Runner') as runner, \
                    patch.object(driver.time, 'monotonic_ns', side_effect=ticks_resume), \
                    patch('subprocess.run') as command:
                runner.return_value.ssh.side_effect = make_remote(probes_resume)
                command.return_value.returncode = 0
                driver.qualify(args_resume, result)
                self.assertTrue(any('--rollback' in call.args[0] for call in command.call_args_list))
                self.assertTrue(any('--ssh-opt=-oConnectTimeout=10' in call.args[0]
                                    for call in command.call_args_list))
            checker.check(result, expected_commit='1' * 40)

            # 2) Review item #3: rollback total time >= 60 s fails even when package rollback < 60 s!
            probes_slow = [
                make_probe('2'),
                make_probe('2'),
                make_probe('1', rx_sha='9' * 64, helper_sha='a' * 64),
            ]
            ticks_slow = iter([0, 4_000_000_000, 60_000_000_000])
            with patch.object(driver, 'package', side_effect=[pkg_a, pkg_b]), \
                    patch.object(driver, 'prove_build_equivalence', return_value=build_eq), \
                    patch.object(driver.deploy, 'Runner') as runner, \
                    patch.object(driver.time, 'monotonic_ns', side_effect=ticks_slow), \
                    patch('subprocess.run') as command:
                runner.return_value.ssh.side_effect = make_remote(probes_slow)
                command.return_value.returncode = 0
                with self.assertRaises(EvidenceError):
                    driver.qualify(args_resume, result)

            # 3) Review item #5 & #7: CLI main() prints cause + rollback + resume commands on failure.
            buf = io.StringIO()
            with patch.object(sys, 'argv', [
                'run_installed.py', '--live', '--resume-from-candidate',
                'fake-jetson', 'a.deb', 'b.deb', '--build-dir', str(root),
                '--confirm-jurisdiction', 'US', '--provenance', str(prov_path),
            ]), patch.object(driver, 'qualify', side_effect=lambda a, state_tracker=None: (
                state_tracker.__setitem__('phase', 'phone_exports'),
                (_ for _ in ()).throw(EvidenceError('OPERATOR_ABORTED_BEFORE_ROLLBACK')),
            )), patch('sys.stdout', buf):
                rc = driver.main()
            self.assertEqual(rc, 1)
            out = buf.getvalue()
            self.assertIn('OPERATOR_ABORTED_BEFORE_ROLLBACK', out)
            self.assertIn('tools/deploy/aa-deploy.sh fake-jetson --rollback', out)
            self.assertIn('--resume-from-candidate', out)
