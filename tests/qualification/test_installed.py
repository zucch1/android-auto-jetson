# SPDX-License-Identifier: GPL-3.0-or-later
"""Hermetic tests. All target and deploy operations are replaced with fakes."""
import copy
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/qualification'))
import check_installed as checker
from common import Document, EvidenceError, load
import fixture
from installed_fixture import receipt
import installed_probe as probe
import run_installed as driver
import test_wireless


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
        checker.check(path, self.paths)
        path.write_text('{"result":"PASS","result":"PASS"}')
        with self.assertRaises(EvidenceError):
            checker.check(path, self.paths)
        path.unlink()

    def test_incomplete_and_inconsistent(self):
        for keys, value in [
            (('result',), 'PENDING'), (('rollback_projection',), 1),
            (('steps', 'install', 'elapsed_ns'), True),
            (('steps', 'rollback', 'elapsed_ns'), 60_000_000_000),
            (('steps', 'rollback', 'version'), '2'),
            (('steps', 'rollback', 'package_digest'), 'e' * 64),
            (('steps', 'upgrade', 'version'), '1'),
            (('inventory', 'after_phone'), '0' * 64),
            (('runtime', 'services', 'aa-receiver.service'), '0' * 64),
            (('runtime', 'build_options', 'CMAKE_BUILD_TYPE'), 'Debug'),
            (('runtime', 'build_options', 'AA_ENABLE_ASAN'), 'ON'),
            (('runtime', 'build_options', 'AA_ENABLE_TEST_HELPER_BUS'), 'ON'),
            (('runtime', 'build_options', 'AA_ENABLE_DEB_PACKAGE'), 'OFF'),
            (('runtime', 'build_options', 'AA_ENABLE_GPU_V4L2'), 'maybe'),
            (('manifests', 'wired'), '0' * 64),
            *((('runtime', key), '0' * 64) for key in checker.DIGESTS),
            *((('steps', 'upgrade', 'checks', key), False) for key in checker.CHECKS),
        ]:
            with self.subTest(keys=keys), self.assertRaises(EvidenceError):
                data = copy.deepcopy(self.good)
                node = data
                for key in keys[:-1]:
                    node = node[key]
                node[keys[-1]] = value
                checker.check_bindings(Document.parse(data), self.paths)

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

    def test_probe_and_projecting(self):
        props = dict(FragmentPath='/usr/lib/systemd/user/aa-receiver.service', DropInPaths='',
                     NeedDaemonReload='no', Restart='on-failure', LimitCORE='0',
                     LimitCORESoft='0', MainPID='10')
        helper_props = dict(props, FragmentPath='/usr/lib/systemd/system/aa-system-helper.service')
        state = {'helper_owned': 'b true', 'introspect': 'org.custom.AndroidAutoReceiver1 .GetState .RegisterConsumer',
                 'pin': 'd' * 64, 'pkg': 'installed 0.0.0+git2.gabcdef', 'journald': 'active'}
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
                return '/usr/bin/aa-wireless-receiver' if '/proc/10/exe' in cmd and fake.last_unit == probe.RECEIVER else '/usr/libexec/aa-system-helper'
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
                ('pin', '0' * 64),
                ('pkg', 'unpacked 0.0.0+git2.gabcdef'),
                ('journald', 'inactive'),
            ):
                with self.subTest(key=key), patch.dict(state, {key: bad_val}), self.assertRaises(ValueError):
                    probe.probe()

        with patch.object(probe, 'run', return_value='st "projecting" 1'):
            probe.projecting()
        for bad in ('st "idle" 0', 'st "projecting" 0'):
            with patch.object(probe, 'run', return_value=bad), self.assertRaises(ValueError):
                probe.projecting()

    def test_repeat_only_affected_transport(self):
        runtime = Document.parse(self.good['runtime'])
        manifest = load(self.paths['wired'])
        del manifest.child('provenance').child('dependency_versions').values[checker.PIN]
        self.assertEqual(checker.differences(runtime, manifest), ['package_digest'])
        self.assertEqual(checker.differences(runtime, load(self.paths['wireless'])), [])

    def test_retention(self):
        config = '[Journal]\n' + '\n'.join(f'{k}={v}' for k, v in probe.LIMITS.items())
        probe.retention(config)
        for bad in ('', config.replace('[Journal]', '[Other]'), config + '\nSystemMaxUse=0'):
            with self.assertRaises(ValueError):
                probe.retention(bad)

    def test_service(self):
        props = dict(FragmentPath='/usr/lib/systemd/user/aa-receiver.service', DropInPaths='',
                     NeedDaemonReload='no', Restart='on-failure', LimitCORE='0',
                     LimitCORESoft='0', MainPID='10')

        def fake(*cmd):
            if 'show' in cmd:
                return '\n'.join(f'{k}={v}' for k, v in props.items())
            if 'is-active' in cmd:
                return 'active'
            if 'readlink' in cmd:
                return '/usr/bin/aa-wireless-receiver'
            if 'journalctl' in cmd:
                return '{"MESSAGE":"synthetic"}'
            return 'd' * 64

        with patch.object(probe, 'run', fake):
            args = probe.RECEIVER, '/usr/bin/aa-wireless-receiver'
            self.assertEqual(probe.service(*args), 'd' * 64)
            for key in ('LimitCORESoft', 'DropInPaths', 'Restart', 'FragmentPath'):
                with patch.dict(props, {key: 'bad'}), self.assertRaises(ValueError):
                    probe.service(*args)

    def test_driver(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            # Both exports normally live in one directory. Keep fixture paths
            # separate to avoid collisions between synthetic artifacts.
            import shutil
            for mode, path in self.paths.items():
                shutil.copytree(path.parent, root / mode)
                data = json.loads(path.read_text())

                def relocate(obj):
                    if isinstance(obj, dict):
                        if set(obj) == {'path', 'sha256'}:
                            obj['path'] = mode + '/' + obj['path']
                        for item in obj.values():
                            relocate(item)
                relocate(data)
                (root / path.name).write_text(json.dumps(data))
            result = root / 'installed.json'
            args = SimpleNamespace(target='fake', baseline='a', candidate='b',
                                   confirm_jurisdiction='US', provenance=root / 'prov.json',
                                   ssh_opt=['-oConnectTimeout=10'])
            runtime = self.good['runtime']
            packages = [dict(runtime, version='1', package_digest='1' * 64),
                        dict(runtime, version='2')]
            versions = iter(['1', '2', '2', '1'])

            def remote(label, script):
                if label == 'inventory':
                    return 'INFOTAINMENT_STATUS=present\n'
                if label == 'probe':
                    return json.dumps(dict(version=next(versions),
                                           **{k: runtime[k] for k in ('model', 'services',
                                                                      'configuration_digest')}))
                return ''

            with patch.object(driver, 'package', side_effect=packages), \
                    patch.object(driver.deploy, 'Runner') as runner, \
                    patch('builtins.input', return_value=''), \
                    patch('subprocess.run') as command:
                runner.return_value.ssh.side_effect = remote
                command.return_value.returncode = 0
                driver.qualify(args, result)
                self.assertTrue(any('--rollback' in call.args[0] for call in command.call_args_list))
                self.assertTrue(any('--ssh-opt=-oConnectTimeout=10' in call.args[0]
                                    for call in command.call_args_list))
            checker.check(result)
            self.assertEqual(load(args.provenance).child('dependency_versions').text(checker.PIN),
                             runtime['package_digest'])
            # Rollback at or above 60 s must fail and leave result PENDING.
            slow_ticks = iter([0, 1000, 2000, 3000, 4000, 60_000_004_000])
            versions = iter(['1', '2', '2', '1'])
            with patch.object(driver, 'package', side_effect=packages), \
                    patch.object(driver.deploy, 'Runner') as runner, \
                    patch('builtins.input', return_value=''), \
                    patch.object(driver.time, 'monotonic_ns', side_effect=slow_ticks), \
                    patch('subprocess.run') as command:
                runner.return_value.ssh.side_effect = remote
                command.return_value.returncode = 0
                with self.assertRaises(EvidenceError):
                    driver.qualify(args, result)
                self.assertEqual(load(result).get('result'), 'PENDING')
            # Deploy failure leaves result PENDING.
            with patch.object(driver, 'package', side_effect=packages), \
                    patch.object(driver.deploy, 'Runner') as runner, \
                    patch('subprocess.run') as command:
                runner.return_value.ssh.side_effect = remote
                command.side_effect = [None, driver.subprocess.CalledProcessError(1, 'fake')]
                with self.assertRaises(driver.subprocess.CalledProcessError):
                    driver.qualify(args, result)
                self.assertEqual(load(result).get('result'), 'PENDING')
