# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the CI apt helper against stub commands and temporary apt sources."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MIRROR = 'https://us-east-1.ec2.archive.ubuntu.com/ubuntu/'
ARCHIVE = 'http://archive.ubuntu.com/ubuntu/'

# Bash gets only this directory on PATH. sudo forwards to the stubs and
# permits the real tee and sed to edit only the fixture files.
STUBS = {
    'sudo': r"""
case $1 in
  tee)
    [[ $# == 2 && $2 == "$APT_CONFIG_DIR/apt-mirrors.txt" ]] || exit 98
    printf 'rewrite mirror list\n' >> "$TRACE"
    ;;
  sed)
    [[ $# == 5 && $5 == "$APT_CONFIG_DIR/sources.list.d/ubuntu.sources" ]] || exit 98
    printf 'rewrite direct source\n' >> "$TRACE"
    ;;
  mv)
    [[ $# == 3 && $2 == "$APT_CONFIG_DIR/sources.list.d/"* && $3 == "$2.disabled" ]] || exit 98
    printf 'disable %s\n' "${2##*/}" >> "$TRACE"
    ;;
  apt-get|timeout) ;;
  *) exit 98 ;;
esac
exec "$@"
""",
    'timeout': r"""
export APT_TEST_TIMEOUT=$1
shift
[[ $1 == apt-get ]] || exit 98
exec "$@"
""",
    'apt-get': r"""
mirror=$(< "$APT_CONFIG_DIR/apt-mirrors.txt")
case $mirror in
  http://archive.ubuntu.com/ubuntu/) archive=fallback ;;
  *) archive=runner ;;
esac
printf '%s %s %s\n' "$archive" "${APT_TEST_TIMEOUT:-untimed}" "$*" >> "$TRACE"
case "$archive $*" in
  runner*' --error-on=any update') exit "$RUNNER_UPDATE" ;;
  runner*' --download-only install '*) exit "$RUNNER_DOWNLOAD" ;;
  fallback*' --error-on=any update') exit "$FALLBACK_UPDATE" ;;
  fallback*' --download-only install '*) exit "$FALLBACK_DOWNLOAD" ;;
  *' --no-download install '*) exit 0 ;;
  *) exit 98 ;;
esac
""",
}

APT_OPTS = '-o Acquire::Retries=5 -o Acquire::http::Timeout=30 -o Acquire::https::Timeout=30'
PACKAGES = '--no-install-recommends -y cmake ninja-build'
RUNNER_UPDATE = f'runner 17 {APT_OPTS} --error-on=any update'
RUNNER_DOWNLOAD = f'runner 23 {APT_OPTS} --download-only install {PACKAGES}'
FALLBACK_UPDATE = f'fallback 17 {APT_OPTS} --error-on=any update'
FALLBACK_DOWNLOAD = f'fallback 23 {APT_OPTS} --download-only install {PACKAGES}'
INSTALL = f'untimed {APT_OPTS} --no-download install {PACKAGES}'
SWITCH = ['rewrite mirror list', 'rewrite direct source']
DISABLE = 'disable microsoft-prod.list'


class AptFallbackTest(unittest.TestCase):
    def run_case(self, expected, *, switched=False, status=0, **failures):
        with tempfile.TemporaryDirectory(prefix='ci-apt-fallback-') as temp:
            root = Path(temp)
            commands = root / 'bin'
            commands.mkdir()
            for name, body in STUBS.items():
                stub = commands / name
                stub.write_text('#!/bin/bash\nset -euo pipefail\n' + body, encoding='utf-8')
                stub.chmod(0o755)
            for name in ('tee', 'sed', 'mv'):
                (commands / name).symlink_to(shutil.which(name, path='/usr/bin:/bin'))

            apt = root / 'etc' / 'apt'
            sources = apt / 'sources.list.d' / 'ubuntu.sources'
            sources.parent.mkdir(parents=True)
            mirrors = apt / 'apt-mirrors.txt'
            mirrors.write_text(MIRROR + '\n', encoding='utf-8')
            sources.write_text(f'URIs: {MIRROR}\n', encoding='utf-8')
            third_party = sources.parent / 'microsoft-prod.list'
            third_party.write_text('deb https://packages.microsoft.com/ubuntu/24.04/prod noble main\n',
                                   encoding='utf-8')
            trace = root / 'trace'
            trace.touch()

            env = {
                'PATH': str(commands),
                'APT_CONFIG_DIR': str(apt),
                'APT_UPDATE_S': '17',
                'APT_DL_S': '23',
                'TRACE': str(trace),
                'RUNNER_UPDATE': '0',
                'RUNNER_DOWNLOAD': '0',
                'FALLBACK_UPDATE': '0',
                'FALLBACK_DOWNLOAD': '0',
                **{name: str(code) for name, code in failures.items()},
            }
            done = subprocess.run(
                ['/bin/bash', '--noprofile', '--norc', '-euo', 'pipefail', '-c',
                 'source tools/ci/apt-fallback.sh\napt_update\napt_get_install "$@"',
                 'apt-fallback-test', *PACKAGES.split()],
                cwd=ROOT, env=env, capture_output=True, text=True, timeout=5, check=False,
            )
            output = done.stdout + done.stderr
            self.assertEqual(done.returncode, status, output)
            self.assertEqual(trace.read_text(encoding='utf-8').splitlines(),
                             [DISABLE, *expected], output)
            self.assertFalse(third_party.exists())
            self.assertTrue(third_party.with_name('microsoft-prod.list.disabled').exists())
            uri = ARCHIVE if switched else MIRROR
            self.assertEqual(mirrors.read_text(encoding='utf-8'), uri + '\n')
            self.assertEqual(sources.read_text(encoding='utf-8'), f'URIs: {uri}\n')

    def test_runner_mirror_succeeds(self):
        self.run_case([RUNNER_UPDATE, RUNNER_DOWNLOAD, f'runner {INSTALL}'])

    def test_runner_update_times_out(self):
        self.run_case([RUNNER_UPDATE, *SWITCH, FALLBACK_UPDATE, FALLBACK_DOWNLOAD, f'fallback {INSTALL}'],
                      switched=True, RUNNER_UPDATE=124)

    def test_runner_download_times_out(self):
        self.run_case([RUNNER_UPDATE, RUNNER_DOWNLOAD, *SWITCH,
                       FALLBACK_UPDATE, FALLBACK_DOWNLOAD, f'fallback {INSTALL}'],
                      switched=True, RUNNER_DOWNLOAD=124)

    def test_fallback_update_fails(self):
        self.run_case([RUNNER_UPDATE, *SWITCH, FALLBACK_UPDATE],
                      switched=True, status=100, RUNNER_UPDATE=124, FALLBACK_UPDATE=100)
        self.run_case([RUNNER_UPDATE, RUNNER_DOWNLOAD, *SWITCH, FALLBACK_UPDATE],
                      switched=True, status=100, RUNNER_DOWNLOAD=124, FALLBACK_UPDATE=100)

    def test_fallback_download_fails_after_update_switch(self):
        self.run_case([RUNNER_UPDATE, *SWITCH, FALLBACK_UPDATE, FALLBACK_DOWNLOAD],
                      switched=True, status=1, RUNNER_UPDATE=100, FALLBACK_DOWNLOAD=124)

    def test_fallback_download_fails_after_download_switch(self):
        self.run_case([RUNNER_UPDATE, RUNNER_DOWNLOAD, *SWITCH, FALLBACK_UPDATE, FALLBACK_DOWNLOAD],
                      switched=True, status=100, RUNNER_DOWNLOAD=124, FALLBACK_DOWNLOAD=100)


if __name__ == '__main__':
    unittest.main()
