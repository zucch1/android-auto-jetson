# SPDX-License-Identifier: GPL-3.0-or-later
"""Owner-operated host driver. Only --live contacts or modifies the Jetson."""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import time

from check_installed import (
    BUILD_BINARY_KEYS, MAX_ROLLBACK_NS, MODES, PIN, SCHEMA,
    assess, commit_sha, digest, export_binding_digest, parse_build_options, sha, validate,
)
from check_privacy import check_text_values
from common import Document, EvidenceError, load, require

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tools.build import hardening
from tools.deploy import aa_deploy as deploy

RESULT = ROOT / 'docs/qualification/installed.json'
PROBE = Path(__file__).with_name('installed_probe.py')


def utc_now() -> str:
    return datetime.now(timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')


def safe_error_message(error: BaseException) -> str:
    """Format a failure cause without leaking secrets or phone identifiers."""
    if isinstance(error, EvidenceError):
        return error.code
    if isinstance(error, subprocess.CalledProcessError):
        cmd = error.cmd[0] if isinstance(error.cmd, (list, tuple)) and error.cmd else str(error.cmd)
        detail = f'command {Path(str(cmd)).name} exited {error.returncode}'
        stderr = (error.stderr or '').strip()
        if stderr:
            first_line = stderr.splitlines()[0][:200]
            try:
                check_text_values(first_line)
                detail += f': {first_line}'
            except EvidenceError:
                detail += ' (stderr withheld by privacy filter)'
        return detail
    text = str(error).strip()[:200]
    if not text:
        return type(error).__name__
    try:
        check_text_values(text)
        return f'{type(error).__name__}: {text}'
    except EvidenceError:
        return f'{type(error).__name__} (details withheld by privacy filter)'


def package(path: Path, *, require_metadata: bool = False) -> dict:
    fields = deploy.inspect_local_deb(path)
    source = subprocess.check_output(['dpkg-deb', '-f', path, 'X-AA-Source-Digest'], text=True).strip()
    source_commit = subprocess.check_output(['dpkg-deb', '-f', path, 'X-AA-Source-Commit'], text=True).strip()
    raw_options = subprocess.check_output(['dpkg-deb', '-f', path, 'X-AA-Build-Options'], text=True).strip()
    build_options = parse_build_options(raw_options) if (require_metadata or raw_options) else None
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        subprocess.run(['dpkg-deb', '-x', path, root], check=True, capture_output=True)
        programs = sorted((root / 'usr/bin').glob('aa-*')) + [root / 'usr/libexec/aa-system-helper']
        images = {p.name for p in programs}
        require({'aa-wired-receiver', 'aa-wireless-receiver', 'aa-dummy-display'} <= images,
                'MISSING_PROGRAM')
        hardening_checked = []
        hardening_failures = []
        for program in programs:
            rel = program.relative_to(root).as_posix()
            hardening_checked.append(rel)
            fails = hardening.check(program)
            if fails:
                hardening_failures.append(f'{rel}:{",".join(fails)}')
        require(not hardening_failures, 'ELF_HARDENING')
        libs = sorted((root / 'usr/lib/android-auto-receiver').glob('*.so.*'))
        require(len(libs) >= 2, 'MISSING_LIBRARIES')
        packaged_files = {p.relative_to(root).as_posix(): sha(p) for p in programs + libs}
    result = dict(
        version=fields['Version'],
        source_digest=source,
        source_commit=source_commit,
        package_digest=fields['SHA256'],
        packaged_files=packaged_files,
        elf_hardening_checked=hardening_checked,
        elf_hardening_failures=hardening_failures,
        build_artifact_digest=hashlib.sha256(
            json.dumps(packaged_files, sort_keys=True).encode()
        ).hexdigest(),
    )
    if build_options is not None:
        result['build_options'] = build_options
    return result


def _find_build_binary(build_dir: Path, name: str) -> Path:
    candidates = [p for p in build_dir.rglob(name)
                  if p.is_file() and 'CMakeFiles' not in p.parts]
    require(len(candidates) >= 1, f'MISSING_BUILD_BINARY:{name}')
    candidates.sort(key=lambda p: (len(p.parts), str(p)))
    return candidates[0]


def prove_build_equivalence(build_dir: Path, candidate_pkg: dict) -> dict:
    """Decision A: prove cmake --install --strip of build_dir produces exact packaged files."""
    build_binaries = {name: sha(_find_build_binary(build_dir, name)) for name in sorted(BUILD_BINARY_KEYS)}
    with tempfile.TemporaryDirectory(prefix='aa-strip-verify-') as directory:
        stage = Path(directory)
        subprocess.run(
            ['cmake', '--install', str(build_dir), '--prefix', '/usr',
             '--component', 'receiver-deb', '--strip'],
            check=True, capture_output=True, text=True,
            env={**subprocess.os.environ, 'DESTDIR': str(stage)},
        )
        for rel, expected_sha in candidate_pkg['packaged_files'].items():
            staged = stage / rel
            require(staged.is_file(), f'MISSING_STAGED_FILE:{rel}')
            require(sha(staged) == expected_sha, f'STRIP_EQUIVALENCE_MISMATCH:{rel}')
    return {
        'strip_install_verified': True,
        'build_binaries': build_binaries,
        'packaged_files': candidate_pkg['packaged_files'],
        'elf_hardening_checked': candidate_pkg['elf_hardening_checked'],
        'elf_hardening_failures': candidate_pkg['elf_hardening_failures'],
    }


def provenance(runtime: dict, build_eq: dict) -> dict:
    deps = {
        PIN: runtime['package_digest'],
        'source_commit': runtime['source_commit'],
        **{f'{name}.sha256': digest_hex for name, digest_hex in build_eq['build_binaries'].items()},
    }
    return {
        key: runtime[key]
        for key in ('source_digest', 'build_artifact_digest', 'configuration_digest')
    } | {
        'service_definitions': [dict(name=k, digest=v) for k, v in runtime['services'].items()],
        'dependency_versions': deps,
        'target_hardware_state': {'model': runtime['model']},
        'package_digest': None,
        'equivalence_status': 'provisional',
    }


def build_clean_infotainment_script(infotainment_dir: str) -> str:
    """Hash HEAD, non-ignored status, and tracked+untracked non-ignored files only."""
    dir_expr = deploy.remote_path_expr(infotainment_dir)
    return (
        f'set -euo pipefail\n'
        f'dir={dir_expr}\n'
        'if [ ! -d "$dir" ] || ! git -C "$dir" rev-parse HEAD >/dev/null 2>&1; then\n'
        '  echo "infotainment: directory missing or not a git checkout" >&2\n'
        '  exit 1\n'
        'fi\n'
        'python3 - "$dir" <<\'PY\'\n'
        'import hashlib, json, subprocess, sys\n'
        'from pathlib import Path\n'
        'root = Path(sys.argv[1])\n'
        'head = subprocess.check_output(["git", "-C", str(root), "rev-parse", "HEAD"], text=True).strip()\n'
        'status = subprocess.check_output(["git", "--no-optional-locks", "-C", str(root), "status", "--porcelain", "--untracked-files=normal"], text=True)\n'
        'raw_files = subprocess.check_output(["git", "-C", str(root), "ls-files", "-z", "--cached", "--others", "--exclude-standard"])\n'
        'files = {}\n'
        'for entry in sorted(x.decode("utf-8", "surrogateescape") for x in raw_files.split(b"\\0") if x):\n'
        '    p = root / entry\n'
        '    if p.is_file() and not p.is_symlink():\n'
        '        files[entry] = hashlib.sha256(p.read_bytes()).hexdigest()\n'
        'print(json.dumps({"status": "present", "head": head, "git_status": status, "files": files}, sort_keys=True))\n'
        'PY\n'
    )


def diff_infotainment(before: dict, current: dict) -> list[str]:
    changed = []
    if before.get('head') != current.get('head'):
        changed.append('HEAD')
    if before.get('git_status') != current.get('git_status'):
        changed.append('git-status')
    old_files = before.get('files', {})
    new_files = current.get('files', {})
    for path in sorted(set(old_files) | set(new_files)):
        if old_files.get(path) != new_files.get(path):
            changed.append(path)
    return changed


def publish(path: Path, data: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile('w', dir=path.parent, delete=False) as stream:
        temp = Path(stream.name)
        json.dump(data, stream, indent=2)
        stream.write('\n')
    temp.replace(path)


def _load_installed_smokes(path: Path, packaged_files: dict[str, str]) -> tuple[dict | None, list[str]]:
    if not path.is_file():
        return None, [f'installed smokes file missing: {path}']
    try:
        doc = load(path)
        doc.keys({'wired', 'wireless'})
        for mode, rel_rx in (('wired', 'usr/bin/aa-wired-receiver'),
                             ('wireless', 'usr/bin/aa-wireless-receiver')):
            smoke = doc.child(mode, fields={'result', 'receiver_sha256', 'display_sha256', 'observed_at_utc'})
            smoke.equal('result', 'PASS')
            smoke.equal('receiver_sha256', packaged_files[rel_rx])
            smoke.equal('display_sha256', packaged_files['usr/bin/aa-dummy-display'])
        return doc.values, []
    except (EvidenceError, OSError, ValueError) as error:
        return None, [f'installed smokes invalid: {safe_error_message(error)}']


def qualify(args, result=RESULT, state_tracker: dict | None = None):
    tracker = state_tracker if state_tracker is not None else {}
    tracker['phase'] = 'preflight'
    a = package(args.baseline)
    b = package(args.candidate, require_metadata=True)
    digest(Document.parse(b), 'source_digest')
    commit_sha(Document.parse(b), 'source_commit')
    subprocess.run(['dpkg', '--compare-versions', a['version'], 'lt', b['version']], check=True)
    build_eq = prove_build_equivalence(args.build_dir, b)
    ssh_opts = list(getattr(args, 'ssh_opt', []))
    remote = deploy.Runner(args.target, ssh_opts, False)
    paths = {mode: result.parent / f'{mode}.json' for mode in MODES}
    state_path = args.provenance.with_suffix('.state.json')
    smokes_path = getattr(args, 'installed_smokes', None) or args.provenance.with_suffix('.smokes.json')

    inventory: dict[str, str] = {}
    before_tree: dict | None = None
    steps: dict[str, dict] = {}

    def run_probe_call(label: str, expr: str) -> dict:
        script = "python3 -I - <<'PYTHON'\n" + PROBE.read_text() + f"\nprint(json.dumps({expr}))\nPYTHON"
        return json.loads(remote.ssh(label, script))

    def snapshot(label: str) -> None:
        nonlocal before_tree
        script = build_clean_infotainment_script(deploy.DEFAULT_INFOTAINMENT_DIR)
        parsed = json.loads(remote.ssh('inventory', script))
        require(parsed.get('status') == 'present', 'MISSING_INVENTORY')
        if before_tree is None:
            before_tree = parsed
        else:
            changed = diff_infotainment(before_tree, parsed)
            if changed:
                shown = ', '.join(changed[:10])
                raise EvidenceError(f'INFOTAINMENT_CHANGED:{shown}')
        inventory[label] = hashlib.sha256(
            json.dumps(parsed, sort_keys=True).encode()
        ).hexdigest()

    def execute(*options: str) -> None:
        ssh_flags = [f'--ssh-opt={opt}' for opt in ssh_opts]
        subprocess.run(
            [sys.executable, '-B', deploy.__file__, args.target, *options, *ssh_flags],
            check=True, capture_output=True, text=True,
        )

    def verify(expected: dict) -> dict:
        execute('--adopt-installed', expected['package_digest'])
        observed = run_probe_call('probe', 'probe()')
        require(observed['version'] == expected['version'], 'WRONG_VERSION')
        return observed

    def restore_services(initial_state: dict) -> dict:
        cmds = ['set -eu']
        for unit, info in initial_state['services'].items():
            ctl = 'systemctl --user' if unit == 'aa-receiver.service' else 'sudo -n systemctl'
            if info.get('active') == 'active':
                cmds.append(f'{ctl} start {unit}')
            else:
                cmds.append(f'{ctl} stop {unit}')
            if info.get('enabled') == 'enabled':
                cmds.append(f'{ctl} enable {unit} >/dev/null 2>&1 || true')
            elif info.get('enabled') == 'disabled':
                cmds.append(f'{ctl} disable {unit} >/dev/null 2>&1 || true')
        remote.ssh('restore', '\n'.join(cmds) + '\n')
        return run_probe_call('final_state', 'capture_state()')

    def install_or_upgrade_phase(name: str, expected: dict, *options: str) -> dict:
        tracker['phase'] = name
        print('Starting', name, flush=True)
        started_at = utc_now()
        start = time.monotonic_ns()
        execute(*options)
        remote.ssh('activate', '''set -eu
sudo -n systemctl start aa-system-helper.service
systemctl --user daemon-reload
systemctl --user restart aa-receiver.service
''')
        elapsed = time.monotonic_ns() - start
        finished_at = utc_now()
        print(name, elapsed, 'ns', flush=True)
        observed = verify(expected)
        snapshot(name)
        steps[name] = {
            'version': expected['version'],
            'package_digest': expected['package_digest'],
            'started_at_utc': started_at,
            'finished_at_utc': finished_at,
            'elapsed_ns': elapsed,
            'adopt_verified': True,
            'probe': observed,
        }
        return observed

    if getattr(args, 'resume_from_candidate', False):
        saved = json.loads(state_path.read_text(encoding='utf-8'))
        initial_state = saved['initial_state']
        before_tree = saved['before_tree']
        inventory = saved['inventory']
        steps = saved['steps']
        runtime = saved['runtime']
        observed = saved['observed']
        tracker['phase'] = 'phone_exports'
        tracker['candidate_version'] = b['version']
        require(verify(b)['version'] == b['version'], 'CANDIDATE_NOT_INSTALLED')
    else:
        publish(result, {'schema': SCHEMA, 'result': 'PENDING'})
        run_probe_call('credentials', 'check_credentials()')
        initial_state = run_probe_call('initial_state', 'capture_state()')
        snapshot('before')
        flags = ['--confirm-jurisdiction', args.confirm_jurisdiction]
        install_or_upgrade_phase('install', a, str(args.baseline), *flags)
        observed = install_or_upgrade_phase('upgrade', b, str(args.candidate), *flags)
        tracker['candidate_version'] = b['version']
        runtime = {
            'model': observed['model'],
            'source_commit': b['source_commit'],
            'source_digest': b['source_digest'],
            'build_artifact_digest': b['build_artifact_digest'],
            'configuration_digest': observed['configuration_digest'],
            'package_digest': b['package_digest'],
            'build_options': b['build_options'],
            'services': {unit: info['unit_sha256'] for unit, info in observed['services'].items()},
        }
        publish(args.provenance, provenance(runtime, build_eq))
        publish(state_path, {
            'initial_state': initial_state,
            'before_tree': before_tree,
            'inventory': inventory,
            'steps': steps,
            'runtime': runtime,
            'observed': observed,
        })

    # Validate phone exports AND installed-package smokes BEFORE rolling back.
    tracker['phase'] = 'phone_exports'
    while True:
        gaps = assess(paths, Document.parse(runtime), build_equivalence=Document.parse(build_eq))
        smokes, smoke_gaps = _load_installed_smokes(smokes_path, build_eq['packaged_files'])
        all_gaps = gaps + smoke_gaps
        if not all_gaps:
            print('Equivalence, phone exports, and installed smokes passed on candidate B.', flush=True)
            break
        print(*all_gaps, sep='\n', flush=True)
        reply = input(
            "Owner: finish exports/smokes on B and press Enter to re-check "
            "(or type 'abort' to stop with B installed): "
        ).strip().lower()
        if reply == 'abort':
            raise EvidenceError('OPERATOR_ABORTED_BEFORE_ROLLBACK')

    post_phone = verify(b)
    require(post_phone['version'] == b['version'] and
            post_phone['configuration_digest'] == observed['configuration_digest'] and
            post_phone['receiver_sha256'] == observed['receiver_sha256'], 'CANDIDATE_DRIFT')
    snapshot('after_phone')
    exports = {mode: export_binding_digest(mode, path) for mode, path in paths.items()}

    # Timed rollback through to restored projection (< 60 s total).
    tracker['phase'] = 'rollback'
    print('Starting rollback (timed through restored projection, limit 60 s)', flush=True)
    started_at = utc_now()
    since_epoch = int(time.time())
    start = time.monotonic_ns()
    execute('--rollback')
    remote.ssh('activate', '''set -eu
sudo -n systemctl start aa-system-helper.service
systemctl --user daemon-reload
systemctl --user restart aa-receiver.service
''')
    package_elapsed = time.monotonic_ns() - start
    print('rollback package+service', package_elapsed, 'ns; waiting for projection on A...', flush=True)

    projection_obs = None
    last_proj_err = 'projection_timeout'
    while True:
        try:
            projection_obs = run_probe_call(
                'projection',
                f"projecting('/usr/bin/aa-wireless-receiver', {since_epoch})",
            )
            break
        except (subprocess.SubprocessError, ValueError, RuntimeError, OSError) as err:
            last_proj_err = safe_error_message(err)
            if time.monotonic_ns() - start >= MAX_ROLLBACK_NS:
                raise EvidenceError(f'ROLLBACK_PROJECTION_TIMEOUT:{last_proj_err}') from err
            time.sleep(1.0)

    total_elapsed = time.monotonic_ns() - start
    finished_at = utc_now()
    print('rollback total (package + projection)', total_elapsed, 'ns', flush=True)
    rollback_probe = verify(a)
    snapshot('rollback')
    steps['rollback'] = {
        'version': a['version'],
        'package_digest': a['package_digest'],
        'started_at_utc': started_at,
        'finished_at_utc': finished_at,
        'package_elapsed_ns': package_elapsed,
        'total_elapsed_ns': total_elapsed,
        'adopt_verified': True,
        'probe': rollback_probe,
        'projection': projection_obs,
    }

    tracker['phase'] = 'restore'
    final_state = restore_services(initial_state)

    data = {
        'schema': SCHEMA,
        'result': 'PASS',
        'generated_at_utc': utc_now(),
        'initial_state': initial_state,
        'final_state': final_state,
        'runtime': runtime,
        'build_equivalence': build_eq,
        'installed_smokes': smokes,
        'steps': steps,
        'inventory': inventory,
        'exports': exports,
    }
    validate(Document.parse(data), paths, expected_commit=b['source_commit'])
    publish(result, data)
    print(f"Baseline package {a['version']} remains installed; service states restored.", flush=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--live', required=True, action='store_true')
    parser.add_argument('target')
    parser.add_argument('baseline', type=Path)
    parser.add_argument('candidate', type=Path)
    parser.add_argument('--build-dir', type=Path, required=True,
                        help='Release CMake build directory used to build the candidate package')
    parser.add_argument('--confirm-jurisdiction', required=True)
    parser.add_argument('--provenance', type=Path, required=True)
    parser.add_argument('--installed-smokes', type=Path, default=None,
                        help='JSON file with short wired/wireless smoke receipts on the installed candidate')
    parser.add_argument('--resume-from-candidate', action='store_true',
                        help='resume after candidate B is already installed using the saved state file')
    parser.add_argument('--ssh-opt', action='append', default=[],
                        help='repeatable verbatim option forwarded to ssh/scp and aa-deploy')
    args = parser.parse_args()
    tracker: dict[str, str] = {'phase': 'init'}
    try:
        if not args.resume_from_candidate:
            require(not args.provenance.exists(), 'USE_NEW_PROVENANCE_PATH')
        qualify(args, state_tracker=tracker)
    except (OSError, ValueError, RuntimeError, EvidenceError, subprocess.SubprocessError,
            EOFError, KeyError) as error:
        print('installed-run: FAIL', safe_error_message(error), flush=True)
        phase = tracker.get('phase', 'unknown')
        print(f'State: stopped during {phase} on {args.target}.', flush=True)
        if phase in {'upgrade', 'phone_exports', 'rollback'}:
            ssh_flags = ' '.join(f'--ssh-opt={shlex.quote(o)}' for o in args.ssh_opt)
            rollback_cmd = f'tools/deploy/aa-deploy.sh {shlex.quote(args.target)} --rollback'
            if ssh_flags:
                rollback_cmd += f' {ssh_flags}'
            print(f'Recovery (roll back to baseline): {rollback_cmd}', flush=True)
            if phase == 'phone_exports':
                resume_cmd = (
                    f'python3 -B tools/qualification/run_installed.py --live --resume-from-candidate '
                    f'{shlex.quote(args.target)} {shlex.quote(str(args.baseline))} '
                    f'{shlex.quote(str(args.candidate))} --build-dir {shlex.quote(str(args.build_dir))} '
                    f'--confirm-jurisdiction {shlex.quote(args.confirm_jurisdiction)} '
                    f'--provenance {shlex.quote(str(args.provenance))}'
                )
                print(f'Recovery (resume from candidate B): {resume_cmd}', flush=True)
        return 1
    print('installed-run: PASS')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
