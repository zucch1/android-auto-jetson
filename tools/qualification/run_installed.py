# SPDX-License-Identifier: GPL-3.0-or-later
"""Owner-operated host driver. Only --live contacts or modifies the Jetson."""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from check_installed import (
    CHECKS, MODES, PIN, SCHEMA, assess, digest, parse_build_options, sha, validate,
)
from common import Document, EvidenceError, require

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tools.build import hardening
from tools.deploy import aa_deploy as deploy

RESULT = ROOT / 'docs/qualification/installed.json'
PROBE = Path(__file__).with_name('installed_probe.py')


def package(path: Path, *, require_metadata: bool = False) -> dict:
    fields = deploy.inspect_local_deb(path)
    source = subprocess.check_output(['dpkg-deb', '-f', path, 'X-AA-Source-Digest'], text=True).strip()
    raw_options = subprocess.check_output(['dpkg-deb', '-f', path, 'X-AA-Build-Options'], text=True).strip()
    build_options = parse_build_options(raw_options) if (require_metadata or raw_options) else None
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        subprocess.run(['dpkg-deb', '-x', path, root], check=True, capture_output=True)
        programs = sorted((root / 'usr/bin').glob('aa-*')) + [root / 'usr/libexec/aa-system-helper']
        images = {p.name for p in programs}
        require({'aa-wired-receiver', 'aa-wireless-receiver', 'aa-dummy-display'} <= images,
                'MISSING_PROGRAM')
        for program in programs:
            require(not hardening.check(program), 'ELF_HARDENING')
        libs = sorted((root / 'usr/lib/android-auto-receiver').glob('*.so.*'))
        require(len(libs) >= 2, 'MISSING_LIBRARIES')
        hashes = {str(p.relative_to(root)): sha(p) for p in programs + libs}
    result = dict(
        version=fields['Version'], source_digest=source, package_digest=fields['SHA256'],
        build_artifact_digest=hashlib.sha256(json.dumps(hashes, sort_keys=True).encode()).hexdigest(),
    )
    if build_options is not None:
        result['build_options'] = build_options
    return result


def provenance(runtime: dict) -> dict:
    return {key: runtime[key] for key in ('source_digest', 'build_artifact_digest',
                                         'configuration_digest')} | {
        'service_definitions': [dict(name=k, digest=v) for k, v in runtime['services'].items()],
        'dependency_versions': {PIN: runtime['package_digest']},
        'target_hardware_state': {'model': runtime['model']},
        'package_digest': None, 'equivalence_status': 'provisional'}


def publish(path: Path, data: dict) -> None:
    with tempfile.NamedTemporaryFile('w', dir=path.parent, delete=False) as stream:
        temp = Path(stream.name)
        json.dump(data, stream, indent=2)
        stream.write('\n')
    temp.replace(path)


def qualify(args, result=RESULT):
    a = package(args.baseline)
    b = package(args.candidate, require_metadata=True)
    digest(Document.parse(b), 'source_digest')
    subprocess.run(['dpkg', '--compare-versions', a['version'], 'lt', b['version']], check=True)
    ssh_opts = list(getattr(args, 'ssh_opt', []))
    remote = deploy.Runner(args.target, ssh_opts, False)
    paths = {mode: result.parent / f'{mode}.json' for mode in MODES}
    inventory, steps = {}, {}

    def snapshot(label):
        script = deploy.build_infotainment_snapshot_script(deploy.DEFAULT_INFOTAINMENT_DIR)
        output = remote.ssh('inventory', script)
        require('INFOTAINMENT_STATUS=present' in output, 'MISSING_INVENTORY')
        inventory[label] = hashlib.sha256(output.encode()).hexdigest()
        require(inventory[label] == inventory['before'], 'INFOTAINMENT_CHANGED')

    def execute(*options):
        ssh_flags = [f'--ssh-opt={opt}' for opt in ssh_opts]
        subprocess.run([sys.executable, '-B', deploy.__file__, args.target, *options, *ssh_flags],
                       check=True, capture_output=True)

    def verify(expected):
        # Reuse the locked archive and full installed-file verifier. It also records
        # an inventory and repairs stale deployment metadata if necessary.
        execute('--adopt-installed', expected['package_digest'])
        script = "python3 -I - <<'PYTHON'\n" + PROBE.read_text() + "\nprint(json.dumps(probe()))\nPYTHON"
        observed = json.loads(remote.ssh('probe', script))
        require(observed.pop('version') == expected['version'], 'WRONG_VERSION')
        return observed

    def phase(name, expected, *options):
        print('Starting', name, flush=True)
        start = time.monotonic_ns()
        execute(*options)
        remote.ssh('activate', '''set -eu
sudo -n systemctl start aa-system-helper.service
systemctl --user daemon-reload
systemctl --user restart aa-receiver.service
''')
        elapsed = time.monotonic_ns() - start
        print(name, elapsed, 'ns', flush=True)
        observed = verify(expected)
        snapshot(name)
        steps[name] = dict(version=expected['version'], package_digest=expected['package_digest'],
                           elapsed_ns=elapsed, checks=dict.fromkeys(CHECKS, True))
        return observed

    publish(result, {'schema': SCHEMA, 'result': 'PENDING'})
    snapshot('before')
    flags = ['--confirm-jurisdiction', args.confirm_jurisdiction]
    phase('install', a, args.baseline, *flags)
    observed = phase('upgrade', b, args.candidate, *flags)
    runtime = {**b, **observed}
    del runtime['version']
    publish(args.provenance, provenance(runtime))
    gaps = assess(paths, Document.parse(runtime))
    if gaps:
        print(*gaps, sep='\n')
    else:
        print('Equivalence: wired and wireless exports match the installed candidate.')
    input('Owner: finish phone exports on B and restore the user service. Enter to roll back. ')
    require(verify(b) == observed, 'CANDIDATE_DRIFT')
    snapshot('after_phone')
    manifests = {mode: sha(path) for mode, path in paths.items()}
    phase('rollback', a, '--rollback')
    input('Owner: restore projection on A through the user service. Enter while projecting. ')
    remote.ssh('projection', "python3 -I - <<'PYTHON'\n" + PROBE.read_text() + "\nprojecting()\nPYTHON")
    snapshot('rollback')
    data = dict(schema=SCHEMA, result='PASS', runtime=runtime, inventory=inventory,
                steps=steps, manifests=manifests, rollback_projection=True)
    validate(Document.parse(data), paths)
    publish(result, data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--live', required=True, action='store_true')
    parser.add_argument('target')
    parser.add_argument('baseline', type=Path)
    parser.add_argument('candidate', type=Path)
    parser.add_argument('--confirm-jurisdiction', required=True)
    parser.add_argument('--provenance', type=Path, required=True)
    parser.add_argument('--ssh-opt', action='append', default=[],
                        help='repeatable verbatim option forwarded to ssh/scp and aa-deploy')
    args = parser.parse_args()
    try:
        require(not args.provenance.exists(), 'USE_NEW_PROVENANCE_PATH')
        qualify(args)
    except (OSError, ValueError, RuntimeError, EvidenceError, subprocess.SubprocessError,
            EOFError, KeyError) as error:
        print('installed-run: FAIL', error.code if isinstance(error, EvidenceError) else type(error).__name__)
        return 1
    print('installed-run: PASS')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
