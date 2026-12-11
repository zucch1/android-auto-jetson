# SPDX-License-Identifier: GPL-3.0-or-later
"""Regression test for the trusted base-revision validators in .github/workflows/ci.yml (review finding P1).

Threat: PR-controlled steps that run BEFORE the "trusted" validator steps of the same job can write
BASH_ENV (or PATH) through $GITHUB_ENV / $GITHUB_PATH, e.g. defining a `python3()` shell function that
returns 0, so the later steps pass without running anything. Fix under test: the validators live in
their own job (fresh runner, nothing of the PR executed first), validator code comes from the base
revision, the PR tree is only a data argument, interpreters are absolute and the env is scrubbed.
The required context `ci/provenance-lint` depends on that job and cannot pass without it.

Checks the structure of the workflow, then runs the job's real `run` script under a poisoned BASH_ENV
with nonexistent validator paths and proves it still FAILS (it must not be satisfiable by shell functions).
Skips (77) when PyYAML is unavailable.
"""
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORKFLOW = ROOT / '.github' / 'workflows' / 'ci.yml'


def check(condition: bool, message: str, detail: str = '') -> None:
    # `detail` is only ever subprocess output or a script body, never workflow step data (those
    # dicts carry `persist-credentials`, which CodeQL treats as a secret source when logged).
    if not condition:
        print(f'FAIL: {message}')
        os.write(2, (detail + '\n').encode('utf-8', 'replace'))
        raise SystemExit(1)


def check_ipc_bench(job: dict) -> None:
    check('needs' not in job and 'if' not in job,
          'the IPC benchmark job must run independently on every CI event')
    check(job['steps'][0]['with']['fetch-depth'] == 0,
          'the benchmark checkout must have history for the base commit')
    check(job['env']['CCACHE_NODIRECT'] == 'true',
          'the benchmark must resolve includes in the current source tree')
    check(job['outputs']['done'] == '${{ steps.complete.outputs.done }}',
          'the benchmark must report its final completion output')
    steps = {step.get('id'): step for step in job['steps']}
    classify, profile, complete = (steps[key] for key in ('classify', 'profile', 'complete'))
    check(job['steps'][-1] is complete, 'benchmark completion must be the final step')
    check(classify['env']['PR_BASE_SHA'] == '${{ github.event.pull_request.base.sha }}'
          and classify['if'] == "github.event_name == 'pull_request'",
          'benchmark classification must use the actual PR base and only run on PRs')
    check(profile['if'] == "steps.classify.outputs.decision != 'unchanged'",
          'the benchmark must run unless classification positively reports unchanged')
    check("-R '^ipc-bench-happy-600$'" in profile['run'] and '--no-tests=error' in profile['run'],
          'the profile must require and run the 600 s CTest registration')
    check(complete['env'] == {
        'DECISION': '${{ steps.classify.outputs.decision }}',
        'PROFILE_OUTCOME': '${{ steps.profile.outcome }}',
    }, 'benchmark completion must use the classification and actual profile outcome')

    # Exercise the workflow shell with bounded stand-ins for Git, CMake, and
    # the classifier. ipc_bench_gate_test.py covers the actual fingerprints.
    stand_ins = """
git() {
    case "$1 $2" in
        'diff --quiet') return "$DIFF_RC" ;;
        'worktree add') mkdir -p "$RUNNER_TEMP/ipc-bench-base"; return "$WORKTREE_RC" ;;
        'worktree remove') return 0 ;;
        *) return 99 ;;
    esac
}
cmake() { return "$CONFIGURE_RC"; }
python3() { return "$CLASSIFIER_RC"; }
"""
    with tempfile.TemporaryDirectory() as tmp:
        output = Path(tmp) / 'output'

        def run_step(script: str, extra_env: dict[str, str]) -> tuple[int, str]:
            output.write_text('', encoding='utf-8')
            result = subprocess.run(
                ['bash', '--noprofile', '--norc', '-e', '-o', 'pipefail', '-c', script],
                env={'PATH': '/usr/bin:/bin', 'GITHUB_OUTPUT': str(output), **extra_env},
                capture_output=True, text=True, check=False,
            )
            return result.returncode, output.read_text(encoding='utf-8').strip()

        for phase, rc in (('', '0'), ('DIFF', '1'), ('DIFF', '128'), ('WORKTREE', '1'),
                          ('CONFIGURE', '1'), ('CLASSIFIER', '1'), ('CLASSIFIER', '2')):
            env = dict(RUNNER_TEMP=tmp, PR_BASE_SHA='base-commit', AA_GOOGLETEST_ARCHIVE='archive',
                       DIFF_RC='0', WORKTREE_RC='0', CONFIGURE_RC='0', CLASSIFIER_RC='0')
            if phase:
                env[f'{phase}_RC'] = rc
            expected = 'decision=run' if phase else 'decision=unchanged'
            check(run_step(stand_ins + classify['run'], env) == (0, expected),
                  f'wrong benchmark decision for {phase or "identical inputs"} exit {rc}')

        for event in ('pull_request', 'push', 'workflow_dispatch'):
            for decision in ('unchanged', 'run', ''):
                for outcome in ('success', 'failure', 'cancelled', 'skipped', ''):
                    env = dict(GITHUB_EVENT_NAME=event, DECISION=decision, PROFILE_OUTCOME=outcome)
                    code, done = run_step(complete['run'], env)
                    if outcome == 'success':
                        check((code, done) == (0, 'done=passed'), 'passing benchmark must record completion')
                    elif (event, decision, outcome) == ('pull_request', 'unchanged', 'skipped'):
                        check((code, done) == (0, 'done=unchanged'), 'unchanged PR must record completion')
                    else:
                        check(code != 0 and not done, f'invalid benchmark completion for {event}/{decision}/{outcome}')


def main() -> int:
    try:
        import yaml
    except ImportError:
        print('SKIP: PyYAML is not installed')
        return 77
    doc = yaml.safe_load(WORKFLOW.read_text(encoding='utf-8'))
    jobs = doc['jobs']

    expected_shards = [f'host-build-test-shard-{n}' for n in (1, 2, 3, 4)]
    for job_id in (*expected_shards, 'base-validators', 'arm64-cross-fixture'):
        job = jobs.get(job_id)
        check(job is not None, f'ci.yml is missing required/gating job {job_id!r}')
        check('needs' not in job,
              f'job {job_id!r} must not depend on a job that runs PR code or could skip it')
        check('if' not in job,
              f'job {job_id!r} must not have a job-level `if:` (a skipped required job counts as passing)')
    for n, shard_id in enumerate(expected_shards, start=1):
        shard_job = jobs[shard_id]
        check('strategy' not in shard_job,
              f'{shard_id} must be an explicit non-matrix job so a cancelled matrix leg cannot aggregate as success')
        outputs = shard_job.get('outputs') or {}
        check('done' in outputs and 'steps.complete.outputs.done' in str(outputs['done']),
              f'{shard_id} must expose outputs.done from its final completion step')
        last_step = shard_job['steps'][-1]
        check(last_step.get('id') == 'complete' and f'done=shard-{n}' in str(last_step.get('run', '')),
              f'{shard_id} last step must record done=shard-{n} in GITHUB_OUTPUT')
    host_gate = jobs.get('host-build-test')
    check(host_gate is not None and host_gate.get('name') == 'ci/host-build-test',
          'ci.yml must report the required ci/host-build-test aggregator context')
    gate_needs = host_gate.get('needs')
    expected_needs = {*expected_shards, 'ipc-bench-600'}
    check(isinstance(gate_needs, list) and set(gate_needs) == expected_needs
          and len(gate_needs) == len(expected_needs),
          'ci/host-build-test must depend on all four shards and the IPC benchmark')
    host_gate_if = str(host_gate.get('if', '')).strip()
    check(host_gate_if in ('always()', '${{ always() }}'),
          'ci/host-build-test `if:` must be `always()` so a cancelled workflow makes the gate run and fail')
    host_gate_first = host_gate['steps'][0]
    gate_env = host_gate_first.get('env') or {}
    for n in (1, 2, 3, 4):
        check(gate_env.get(f'SHARD_{n}_RESULT') == f'${{{{ needs.host-build-test-shard-{n}.result }}}}',
              f'ci/host-build-test must pass needs.host-build-test-shard-{n}.result via env:')
        check(gate_env.get(f'SHARD_{n}_DONE') == f'${{{{ needs.host-build-test-shard-{n}.outputs.done }}}}',
              f'ci/host-build-test must pass needs.host-build-test-shard-{n}.outputs.done via env:')
    check(gate_env.get('IPC_BENCH_RESULT') == '${{ needs.ipc-bench-600.result }}'
          and gate_env.get('IPC_BENCH_DONE') == '${{ needs.ipc-bench-600.outputs.done }}',
          'ci/host-build-test must see the benchmark result and completion output')
    check('run' in host_gate_first, 'ci/host-build-test must have a run step')

    def run_host_gate(overrides: dict[str, str]) -> subprocess.CompletedProcess[str]:
        env = {
            'PATH': '/usr/bin:/bin',
            'GITHUB_EVENT_NAME': 'pull_request',
            'IPC_BENCH_RESULT': 'success', 'IPC_BENCH_DONE': 'passed',
            'SHARD_1_RESULT': 'success', 'SHARD_1_DONE': 'shard-1',
            'SHARD_2_RESULT': 'success', 'SHARD_2_DONE': 'shard-2',
            'SHARD_3_RESULT': 'success', 'SHARD_3_DONE': 'shard-3',
            'SHARD_4_RESULT': 'success', 'SHARD_4_DONE': 'shard-4',
            **overrides,
        }
        return subprocess.run(
            ['bash', '--noprofile', '--norc', '-e', '-o', 'pipefail', '-c', host_gate_first['run']],
            env=env, capture_output=True, text=True, check=False,
        )

    ok_gate = run_host_gate({})
    check(ok_gate.returncode == 0, 'host-build-test gate must pass when all 4 shards prove completion',
          ok_gate.stdout + ok_gate.stderr)
    for n in (1, 2, 3, 4):
        for bad_res in ('failure', 'cancelled', 'skipped', ''):
            res = run_host_gate({f'SHARD_{n}_RESULT': bad_res})
            check(res.returncode != 0,
                  f'host-build-test gate must fail when shard {n} result={bad_res!r}',
                  res.stdout + res.stderr)
        for bad_done in ('', f'shard-{n + 1}', 'ok'):
            res = run_host_gate({f'SHARD_{n}_DONE': bad_done})
            check(res.returncode != 0,
                  f'host-build-test gate must fail when shard {n} done={bad_done!r}',
                  res.stdout + res.stderr)
    for event in ('pull_request', 'push', 'workflow_dispatch'):
        for result in ('success', 'failure', 'cancelled', 'skipped', ''):
            for done in ('passed', 'unchanged', 'run', ''):
                gate = run_host_gate(dict(GITHUB_EVENT_NAME=event, IPC_BENCH_RESULT=result, IPC_BENCH_DONE=done))
                expected = result == 'success' and (done == 'passed' or (event, done) == ('pull_request', 'unchanged'))
                check((gate.returncode == 0) == expected,
                      f'wrong host gate result for benchmark {event}/{result}/{done}', gate.stdout + gate.stderr)
    check_ipc_bench(jobs['ipc-bench-600'])
    release = jobs.get('host-release-build')
    check(release is not None and release.get('name') == 'ci/host-release-build',
          'ci.yml must report the host release build context')
    check('needs' not in release and 'if' not in release,
          'the host release build must run independently on every CI event')
    build_release = next(step for step in release['steps'] if step['name'] == 'Build host release product targets')
    check(build_release['env']['CCACHE_NODIRECT'] == 'true',
          'the release build must resolve includes in the current source tree')
    check('-DAA_ENABLE_DEB_PACKAGE=ON' in build_release['run'] and 'receiver-deb-binaries' in build_release['run'],
          'the release build must build the Debian package binaries')
    staged = next((step for step in release['steps']
                   if step['name'] == 'Assemble and inspect the staged Debian package'), None)
    check(staged is not None and staged.get('env', {}).get('AA_REQUIRE_STAGED_DEB') == '1'
          and "-R '^deb_package_staged$'" in staged['run'],
          'the release build must run the staged package test without allowing a skip')
    shard_action = ROOT / '.github' / 'actions' / 'host-build-test-shard' / 'action.yml'
    shard_steps = yaml.safe_load(shard_action.read_text(encoding='utf-8'))['runs']['steps']
    shard_cache = next(step for step in shard_steps if step['name'] == 'Configure compiler cache')
    check("CCACHE_NODIRECT=true" in shard_cache['run'],
          'host shards must resolve includes in the current source tree')
    trusted = jobs['base-validators']
    triggers = doc.get('on', doc.get(True))
    check({'pull_request', 'push', 'workflow_dispatch'} <= set(triggers), 'unexpected trigger set', str(triggers))
    pr_types = set(triggers['pull_request'].get('types', []))
    check(pr_types == {'opened', 'synchronize', 'reopened', 'edited'},
          'ci.yml pull_request types must include opened/synchronize/reopened/edited so base retargeting runs CI')
    check(not (ROOT / '.github' / 'workflows' / 'pr-retarget-guard.yml').exists(),
          'pr-retarget-guard.yml must be retired now that pull_request edited is restored')
    concurrency = doc.get('concurrency') or {}
    check('github.event.pull_request.number' in str(concurrency.get('group', ''))
          and "github.event_name == 'pull_request'" in str(concurrency.get('cancel-in-progress', '')),
          'ci.yml must key PR concurrency on pull_request.number and cancel superseded PR runs')
    steps = trusted['steps']
    runs = [s for s in steps if 'run' in s]
    uses = [s for s in steps if 'uses' in s]
    check(len(runs) == 1 and steps[-1] is runs[0], 'exactly one run step, and it comes last (after the checkouts)')
    check(all(s['uses'].startswith('actions/checkout@') for s in uses), 'only the pinned checkout action may precede it')
    refs = {(s.get('with') or {}).get('path'): (s.get('with') or {}).get('ref') for s in uses}
    check(refs.get('base') == 'main' and refs.get('pr') is None,
          'validator code must come from the literal ref `main` (not the PR base ref, which can be an '
          'author-pushable aa/** branch, and not an expression that could be empty: actions/checkout then '
          'silently falls back to the event ref); the tree under test is checked out separately as data')
    check('pull_request' not in json.dumps(uses) and 'head' not in json.dumps(refs),
          'validator checkout must not reference PR-controlled refs')
    script = runs[0]['run']
    for needle in ('/usr/bin/env -i', '/usr/bin/python3', '-B -s -E', 'tools/deps/check_manifest.py',
                   'tools/provenance/check.py', 'tools/tls/scan.py', 'symbolic-ref --short HEAD',
                   'refs/remotes/origin/main'):
        check(needle in script, f'trusted run step is missing {needle!r}', script)
    for forbidden in ('GITHUB_ENV', 'GITHUB_PATH', 'source ', '. "$pr', 'tools/provenance/check.sh', 'bash "$pr'):
        check(forbidden not in script, f'trusted run step must not use {forbidden!r}', script)

    gate = jobs['provenance-lint']
    check(gate.get('needs') == 'base-validators' or 'base-validators' in gate.get('needs', []),
          'ci/provenance-lint must depend on the trusted job')
    gate_if = str(gate.get('if', '')).strip()
    check(gate_if in ('!cancelled()', '${{ !cancelled() }}'),
          'ci/provenance-lint `if:` must be exactly `!cancelled()` so it always runs and never skips on edited/retarget')
    first = gate['steps'][0]
    check('needs.base-validators.result' in str(first.get('env', {})) and 'run' in first,
          'the first step of ci/provenance-lint must check the trusted job result before any PR code runs')
    check(jobs['provenance-lint']['name'] == 'ci/provenance-lint', 'required context name changed')

    # Event/result matrix for the gate step (the real script): ONLY `success` passes, for every
    # event type. `workflow_dispatch:skipped` and `push:skipped` used to pass, which let
    # `gh workflow run ci.yml --ref <pr-branch>` produce a green ci/provenance-lint without the
    # base validators (nothing in the diff).
    gate_script = first['run']
    for event in ('pull_request', 'push', 'workflow_dispatch', 'schedule'):
        for result in ('success', 'skipped', 'failure', 'cancelled', ''):
            env = {'PATH': '/usr/bin:/bin', 'EVENT': event, 'BASE_RESULT': result}
            done = subprocess.run(['bash', '--noprofile', '--norc', '-e', '-o', 'pipefail', '-c', gate_script],
                                  env=env, capture_output=True, text=True, check=False)
            check((done.returncode == 0) == (result == 'success'),
                  f'gate: event={event!r} result={result!r} returned {done.returncode}',
                  done.stdout + done.stderr)
    # The dispatch-on-a-non-main-branch case in particular: the validator job is skipped there
    # only if someone put an `if:` back, and the gate must still refuse.
    done = subprocess.run(['bash', '--noprofile', '--norc', '-e', '-o', 'pipefail', '-c', gate_script],
                          env={'PATH': '/usr/bin:/bin', 'EVENT': 'workflow_dispatch', 'BASE_RESULT': 'skipped',
                               'GITHUB_REF': 'refs/heads/aa/some-pr-branch'},
                          capture_output=True, text=True, check=False)
    check(done.returncode != 0, 'workflow_dispatch on a PR branch with base-validators skipped must fail the gate')

    # Merge-parent verification in ci/provenance-lint (after trusted gate and checkout, before PR scripts).
    checkout = gate['steps'][1]
    check(checkout.get('uses', '').startswith('actions/checkout@')
          and (checkout.get('with') or {}).get('ref') is None,
          'step 2 of ci/provenance-lint must check out the PR merge ref without a ref override')
    fetch_depth = (checkout.get('with') or {}).get('fetch-depth')
    check(isinstance(fetch_depth, int) and not isinstance(fetch_depth, bool)
          and (fetch_depth == 0 or fetch_depth >= 2),
          'ci/provenance-lint checkout must set fetch-depth >= 2 (or 0) so HEAD^1 and HEAD^2 exist')

    verify = gate['steps'][2]
    verify_if = str(verify.get('if', '')).strip()
    check(verify_if in ("github.event_name == 'pull_request'", "${{ github.event_name == 'pull_request' }}"),
          'merge-parent verification step must run only on pull_request events')
    verify_env = verify.get('env') or {}
    base_keys = [k for k, v in verify_env.items() if str(v).strip() == '${{ github.event.pull_request.base.sha }}']
    base_ref_keys = [k for k, v in verify_env.items() if str(v).strip() == '${{ github.event.pull_request.base.ref }}']
    head_keys = [k for k, v in verify_env.items() if str(v).strip() == '${{ github.event.pull_request.head.sha }}']
    check(len(base_keys) == 1 and len(base_ref_keys) == 1 and len(head_keys) == 1,
          'merge-parent verification step must pass github.event.pull_request.base.sha, base.ref, and head.sha through env:')
    base_env_key, base_ref_env_key, head_env_key = base_keys[0], base_ref_keys[0], head_keys[0]
    verify_script = verify.get('run', '')
    check(bool(verify_script) and '${{' not in verify_script,
          'merge-parent verification script must not interpolate ${{ }} directly into the shell body')
    for needle in ('HEAD^1', 'HEAD^2', 'git ls-remote --heads', 'https://github.com/${GITHUB_REPOSITORY}',
                   'refs/heads/', 'check-ref-format', 'GITHUB_ACTIONS'):
        check(needle in verify_script, f'merge-parent verification script is missing {needle!r}', verify_script)

    with tempfile.TemporaryDirectory(prefix='ci-merge-parents-test-') as mt:
        mp = Path(mt)
        remote = mp / 'remote'
        remote.mkdir()
        rgit = ['git', '-C', str(remote), '-c', 'user.name=t', '-c', 'user.email=t@example.invalid']
        subprocess.run([*rgit, 'init', '-q', '-b', 'main'], check=True)
        (remote / 'f.txt').write_text('base1\n', encoding='utf-8')
        subprocess.run([*rgit, 'add', 'f.txt'], check=True)
        subprocess.run([*rgit, 'commit', '-q', '-m', 'base1'], check=True)
        base1 = subprocess.run([*rgit, 'rev-parse', 'HEAD'], check=True, capture_output=True, text=True).stdout.strip()

        subprocess.run([*rgit, 'checkout', '-q', '-b', 'pr-head'], check=True)
        (remote / 'pr.txt').write_text('head1\n', encoding='utf-8')
        subprocess.run([*rgit, 'add', 'pr.txt'], check=True)
        subprocess.run([*rgit, 'commit', '-q', '-m', 'head1'], check=True)
        head1 = subprocess.run([*rgit, 'rev-parse', 'HEAD'], check=True, capture_output=True, text=True).stdout.strip()

        subprocess.run([*rgit, 'checkout', '-q', 'main'], check=True)
        (remote / 'f.txt').write_text('base2\n', encoding='utf-8')
        subprocess.run([*rgit, 'add', 'f.txt'], check=True)
        subprocess.run([*rgit, 'commit', '-q', '-m', 'base2'], check=True)
        base2 = subprocess.run([*rgit, 'rev-parse', 'HEAD'], check=True, capture_output=True, text=True).stdout.strip()

        subprocess.run([*rgit, 'checkout', '-q', '--detach', base1], check=True)
        subprocess.run([*rgit, 'merge', '-q', '--no-ff', '-m', 'pr merge', head1], check=True)
        merge_ok = subprocess.run([*rgit, 'rev-parse', 'HEAD'], check=True, capture_output=True, text=True).stdout.strip()
        subprocess.run([*rgit, 'update-ref', 'refs/pull/1/merge', merge_ok], check=True)

        subprocess.run([*rgit, 'checkout', '-q', '--detach', base1], check=True)
        subprocess.run([*rgit, 'merge', '-q', '--no-ff', '-m', 'octopus', head1, base2], check=True)
        merge_octopus = subprocess.run([*rgit, 'rev-parse', 'HEAD'], check=True, capture_output=True, text=True).stdout.strip()
        subprocess.run([*rgit, 'update-ref', 'refs/pull/2/merge', merge_octopus], check=True)

        subprocess.run([*rgit, 'checkout', '-q', '--detach', base2], check=True)
        subprocess.run([*rgit, 'merge', '-q', '--no-ff', '-m', 'moved base pr merge', head1], check=True)
        merge_moved = subprocess.run([*rgit, 'rev-parse', 'HEAD'], check=True, capture_output=True, text=True).stdout.strip()
        subprocess.run([*rgit, 'update-ref', 'refs/pull/3/merge', merge_moved], check=True)

        def make_checkout(name: str, ref: str, depth: int) -> Path:
            cdir = mp / name
            cdir.mkdir()
            cgit = ['git', '-C', str(cdir)]
            subprocess.run([*cgit, 'init', '-q'], check=True)
            subprocess.run([*cgit, 'remote', 'add', 'origin', f'file://{remote}'], check=True)
            subprocess.run([*cgit, 'fetch', '-q', '--no-tags', f'--depth={depth}', 'origin', f'+{ref}:{ref}'], check=True)
            subprocess.run([*cgit, 'checkout', '-q', '--detach', ref], check=True)
            return cdir

        def run_verify(cdir: Path, exp_base: str, exp_head: str, *,
                       base_ref: str = 'main',
                       remote_override: str | None = None,
                       test_mode: str | None = '1',
                       github_actions: str | None = None,
                       github_repo: str | None = None) -> subprocess.CompletedProcess[str]:
            env = {
                'PATH': '/usr/bin:/bin',
                base_env_key: exp_base,
                base_ref_env_key: base_ref,
                head_env_key: exp_head,
            }
            if test_mode is not None:
                env['CI_MERGE_PARENT_TEST_MODE'] = test_mode
            target_remote = f'file://{remote}' if remote_override is None else remote_override
            if target_remote:
                env['CI_MERGE_PARENT_TEST_REMOTE'] = target_remote
            if github_actions is not None:
                env['GITHUB_ACTIONS'] = github_actions
            if github_repo is not None:
                env['GITHUB_REPOSITORY'] = github_repo
            return subprocess.run(
                ['bash', '--noprofile', '--norc', '-e', '-o', 'pipefail', '-c', verify_script],
                env=env, cwd=cdir, capture_output=True, text=True, check=False,
            )

        c_ok = make_checkout('ok-d2', 'refs/pull/1/merge', 2)
        res = run_verify(c_ok, base1, head1)
        check(res.returncode == 0, 'matching depth=2 PR merge checkout must pass', res.stdout + res.stderr)

        # Stale base after retarget (expected base2, current tip base2, actual base1)
        res = run_verify(c_ok, base2, head1)
        out = res.stdout + res.stderr
        check(res.returncode != 0 and base2 in out and base1 in out,
              'stale base SHA must fail and print both expected and actual SHAs', out)

        # Stale head (expected base2, actual head1)
        res = run_verify(c_ok, base1, base2)
        out = res.stdout + res.stderr
        check(res.returncode != 0 and base2 in out and head1 in out,
              'stale head SHA must fail and print both expected and actual SHAs', out)

        # Swapped parents
        res = run_verify(c_ok, head1, base1)
        out = res.stdout + res.stderr
        check(res.returncode != 0 and head1 in out and base1 in out,
              'swapped parent SHAs must fail and print expected/actual SHAs', out)

        # Empty expected SHA
        res = run_verify(c_ok, '', head1)
        check(res.returncode != 0, 'empty expected SHA must fail', res.stdout + res.stderr)

        # Non-merge commit (only 1 parent)
        c_nonmerge = make_checkout('nonmerge-d2', 'refs/heads/pr-head', 2)
        res = run_verify(c_nonmerge, base1, head1)
        out = res.stdout + res.stderr
        check(res.returncode != 0 and base1 in out and head1 in out,
              'non-merge commit must fail and print expected/actual info', out)

        # 3-parent octopus merge
        c_oct = make_checkout('octopus-d2', 'refs/pull/2/merge', 2)
        res = run_verify(c_oct, base1, head1)
        check(res.returncode != 0, '3-parent merge commit must fail', res.stdout + res.stderr)

        # Shallow depth=1 graft (parents unavailable)
        c_d1 = make_checkout('shallow-d1', 'refs/pull/1/merge', 1)
        res = run_verify(c_d1, base1, head1)
        check(res.returncode != 0, 'depth=1 shallow merge checkout without parents must fail', res.stdout + res.stderr)

        # (a) HEAD^1 = newer base tip (base moved from base1 to base2 after event) -> pass
        c_moved = make_checkout('moved-base-d2', 'refs/pull/3/merge', 2)
        res = run_verify(c_moved, base1, head1)
        check(res.returncode == 0,
              'PR merge checkout with HEAD^1 matching current base tip must pass when base moved after event',
              res.stdout + res.stderr)

        # (b) HEAD^1 = some other commit (base2) that is neither event base (base1) nor current tip (base3) -> fail
        subprocess.run([*rgit, 'checkout', '-q', 'main'], check=True)
        (remote / 'f.txt').write_text('base3\n', encoding='utf-8')
        subprocess.run([*rgit, 'add', 'f.txt'], check=True)
        subprocess.run([*rgit, 'commit', '-q', '-m', 'base3'], check=True)
        base3 = subprocess.run([*rgit, 'rev-parse', 'HEAD'], check=True, capture_output=True, text=True).stdout.strip()

        res = run_verify(c_moved, base1, head1)
        out = res.stdout + res.stderr
        check(res.returncode != 0 and base1 in out and base3 in out and base2 in out and head1 in out,
              'HEAD^1 matching neither event base nor current tip must fail and print event base, current tip, and actual parents',
              out)

        # (c) Tip unreadable -> fail closed (missing remote, missing branch, bad BASE_REF, GITHUB_ACTIONS set)
        res = run_verify(c_ok, base1, head1, remote_override=f'file://{mp / "missing-remote"}')
        check(res.returncode != 0, 'unreadable remote tip must fail closed', res.stdout + res.stderr)

        res = run_verify(c_ok, base1, head1, base_ref='no-such-branch')
        check(res.returncode != 0, 'missing remote base ref must fail closed', res.stdout + res.stderr)

        for bad_ref in ('', '../evil', 'main*', '--upload-pack=x', 'a b', 'aa..bb', 'aa/foo.lock'):
            res = run_verify(c_ok, base1, head1, base_ref=bad_ref)
            check(res.returncode != 0, f'invalid BASE_REF {bad_ref!r} must fail closed', res.stdout + res.stderr)

        res = run_verify(c_moved, base1, head1, github_actions='true', github_repo=None)
        check(res.returncode != 0,
              'test remote override must be ignored when GITHUB_ACTIONS is set',
              res.stdout + res.stderr)

    # Executable check: poison the shell the way a PR step could and run the real script.
    with tempfile.TemporaryDirectory(prefix='ci-trust-test-') as t:
        tmp = Path(t)
        ws = tmp / 'ws'
        (ws / 'base').mkdir(parents=True)  # base checkout without the validators: they must be reported missing
        (ws / 'pr').mkdir()
        poison = tmp / 'poison.sh'
        poison.write_text('python3() { return 0; }\nenv() { return 0; }\ncd() { return 0; }\n'
                          'python() { return 0; }\ncheck_manifest() { return 0; }\n', encoding='utf-8')
        env = {'PATH': '/usr/bin:/bin', 'BASH_ENV': str(poison), 'GITHUB_WORKSPACE': str(ws), 'RUNNER_TEMP': str(tmp)}
        done = subprocess.run(['bash', '--noprofile', '--norc', '-e', '-o', 'pipefail', '-c', script], env=env,
                              capture_output=True, text=True, check=False, cwd=tmp)
        check(done.returncode != 0, 'poisoned BASH_ENV made the trusted step pass with nonexistent validators',
              done.stdout + done.stderr)
        # And with real validators the same poisoned shell still reaches the real interpreter.
        base = tmp / 'ws2' / 'base'
        pr = tmp / 'ws2' / 'pr'
        for d in (base, pr):
            d.mkdir(parents=True)
            subprocess.run(f'git -C {ROOT} archive HEAD | tar -x -C {d}', shell=True, check=True)
        # The base dir must look like actions/checkout of `main`: on branch main at origin/main.
        git = ['git', '-C', str(base), '-c', 'user.name=t', '-c', 'user.email=t@example.invalid']
        subprocess.run([*git, 'init', '-q', '-b', 'main'], check=True)
        subprocess.run([*git, 'add', '-A'], check=True, capture_output=True)
        subprocess.run([*git, 'commit', '-q', '-m', 'base'], check=True, capture_output=True)
        subprocess.run([*git, 'update-ref', 'refs/remotes/origin/main', 'HEAD'], check=True)
        env['GITHUB_WORKSPACE'] = str(tmp / 'ws2')
        done = subprocess.run(['bash', '--noprofile', '--norc', '-e', '-o', 'pipefail', '-c', script], env=env,
                              capture_output=True, text=True, check=False, cwd=tmp)
        check(done.returncode == 0 and 'provenance-check: PASS' in done.stdout and 'tls-key-scan: PASS' in done.stdout,
              'the validators did not really run under a poisoned shell', done.stdout + done.stderr)
        # A validator checkout that is not main (the silent fallback to the event ref) must fail,
        # however good the validators are.
        env['GITHUB_WORKSPACE'] = str(tmp / 'ws2')
        subprocess.run([*git, 'switch', '-q', '-c', 'event-ref'], check=True)
        done = subprocess.run(['bash', '--noprofile', '--norc', '-e', '-o', 'pipefail', '-c', script], env=env,
                              capture_output=True, text=True, check=False, cwd=tmp)
        check(done.returncode != 0 and 'not on branch main' in done.stdout,
              'a validator checkout on another ref must fail the trusted job', done.stdout + done.stderr)
        subprocess.run([*git, 'switch', '-q', 'main'], check=True)
    print('ci workflow trust test: PASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
