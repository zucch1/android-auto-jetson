#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Record what is installed and running on this Jetson. Reads only; changes nothing.

Without --out it only prints the state and the commands that repair what is wrong.
Run it as the session user, on the Jetson, in a shell where `sudo -n` works.
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import shlex
import stat
import subprocess
import sys
import time

PACKAGE = 'android-auto-receiver'
HELPER, RECEIVER = 'aa-system-helper.service', 'aa-receiver.service'
EXECUTABLES = {HELPER: '/usr/libexec/aa-system-helper', RECEIVER: '/usr/bin/aa-wireless-receiver'}
BUS, OBJECT = 'org.custom.AndroidAutoReceiver', '/org/custom/AndroidAutoReceiver'
CONFIG = '/etc/android-auto-receiver'
DEPLOY_STATE = '/var/lib/android-auto-receiver/deploy'
RESTART = 'systemctl --user daemon-reload && systemctl --user restart aa-receiver.service'
REPAIR_PIN = (f"sha256sum {EXECUTABLES[RECEIVER]} | cut -d' ' -f1 | sudo tee {CONFIG}/receiver.sha256 "
              f'>/dev/null && sudo systemctl restart {HELPER}')
JOURNALD = {'SystemMaxUse': '256M', 'RuntimeMaxUse': '64M', 'MaxRetentionSec': '14day',
            'RateLimitIntervalSec': '30s', 'RateLimitBurst': '1000'}
# One late picture could still come from the receiver that was stopped.
PICTURES = 10
PROPERTIES = ('ActiveState', 'UnitFileState', 'FragmentPath', 'DropInPaths', 'NeedDaemonReload',
              'MainPID', 'Restart', 'LimitCORE', 'LimitCORESoft')


def run(*command: str) -> str:
    """Output of a read-only command, or '' when it fails: the checker rejects an empty value."""
    result = subprocess.run(command, capture_output=True, text=True, timeout=60, check=False)
    return result.stdout.strip() if result.returncode == 0 else ''


def sudo(*command: str) -> str:
    return run('sudo', '-n', *command)


def digest(value: object) -> str:
    return hashlib.sha256(json.dumps(value, sort_keys=True).encode()).hexdigest()


def file_hashes(root: Path, names: list[str]) -> dict[str, str]:
    """Hash the regular files among names (absolute or relative) below root."""
    paths = {name.lstrip('/'): root / name.lstrip('/') for name in names}
    return {name: hashlib.sha256(path.read_bytes()).hexdigest()
            for name, path in sorted(paths.items()) if path.is_file() and not path.is_symlink()}


def properties(text: str) -> dict[str, str]:
    return dict(line.split('=', 1) for line in text.splitlines() if '=' in line)


def systemctl(unit: str) -> tuple[str, ...]:
    return ('systemctl', '--user') if unit == RECEIVER else ('systemctl',)


def service(unit: str) -> dict:
    observed = properties(run(*systemctl(unit), 'show', unit, '-p', ','.join(PROPERTIES)))
    observed = {key: observed.get(key, '') for key in PROPERTIES}
    pid = observed.pop('MainPID')
    observed['running_sha256'] = sudo('sha256sum', f'/proc/{pid}/exe')[:64] if pid not in ('', '0') else ''
    journal = ('journalctl', '--user') if unit == RECEIVER else ('sudo', '-n', 'journalctl')
    observed['logged'] = bool(run(*journal, '-b', '-u', unit, '-n', '1', '-o', 'cat', '--no-pager'))
    return observed


def credential() -> str:
    """'ok' only for user drop-ins that set HU_KEY_PATH and nothing else. Never returns the path."""
    show = properties(run('systemctl', '--user', 'show', RECEIVER, '-p', 'DropInPaths,Environment'))
    for path in show.get('DropInPaths', '').split():
        for line in map(str.strip, Path(path).read_text(encoding='utf-8').splitlines()):
            if line and line[0] not in '#;[' and 'HU_KEY_PATH=' not in line.partition('=')[2][:13]:
                return 'a drop-in changes other settings'
    environment = shlex.split(show.get('Environment', ''))
    if len(environment) != 1 or not environment[0].startswith('HU_KEY_PATH='):
        return 'HU_KEY_PATH is not the one variable set for the service'
    try:
        found = os.stat(environment[0].partition('=')[2])
    except OSError:
        return 'the HU_KEY_PATH file is missing'
    private = stat.S_ISREG(found.st_mode) and found.st_uid == os.getuid() and not found.st_mode & 0o077
    return 'ok' if private else 'the HU_KEY_PATH file must be yours, with mode 0600'


def journald() -> dict[str, str]:
    values = properties(run('systemd-analyze', 'cat-config', 'systemd/journald.conf'))
    return {key: values.get(key, '') for key in JOURNALD}


def last_run(entries: list[str]) -> str:
    """The deploy or rollback that put the installed package there, or ''. Its name starts with its UTC start.

    A refused run leaves a folder too, but only a run that changed the package lists the packages afterwards.
    A rollback that needed several tries began with the first one.
    """
    runs = sorted(name for name in entries if name.endswith(('-deploy', '-rollback')))
    finished = [index for index, name in enumerate(runs) if f'{name}/dpkg-query-after.txt' in entries]
    if not finished:
        return ''
    index = finished[-1]
    while runs[index].endswith('-rollback') and index and index - 1 not in finished \
            and runs[index - 1].endswith('-rollback'):
        index -= 1
    return runs[index]


def deployment() -> dict[str, str]:
    """What the deploy tool recorded."""
    current = properties(sudo('cat', f'{DEPLOY_STATE}/current.env'))
    previous = properties(sudo('cat', f'{DEPLOY_STATE}/previous.env'))
    runs = sudo('find', f'{DEPLOY_STATE}/runs', '-mindepth', '1', '-maxdepth', '2', '-printf', r'%P\n')
    return {'version': current.get('VERSION', ''), 'package_sha256': current.get('DEB_SHA256', ''),
            'rollback_to': previous.get('VERSION', ''), 'run': last_run(runs.splitlines())}


def infotainment(root: Path) -> dict[str, str]:
    """HEAD and every file that Git does not ignore."""
    names = run('git', '-C', str(root), 'ls-files', '-z', '-co', '--exclude-standard')
    return {'HEAD': run('git', '-C', str(root), 'rev-parse', 'HEAD'),
            **file_hashes(root, [name for name in names.split('\0') if name])}


def resumed(log: str, started_ns: int) -> int | None:
    """When the display had drawn PICTURES new pictures after started_ns, or None if it has not."""
    painted = []
    for line in log.splitlines():
        if line.startswith('{"event":"video_presented"'):
            try:
                painted.append(json.loads(line)['completed_ns'])
            except (ValueError, KeyError):
                continue  # the display is still writing its last line
    painted = sorted(stamp for stamp in painted if stamp > started_ns)
    return painted[PICTURES - 1] if len(painted) >= PICTURES else None


def projection(display_log: Path) -> dict:
    """Pictures drawn since the service last started. The log and systemd share one clock."""
    show = properties(run('systemctl', '--user', 'show', RECEIVER, '-p', 'MainPID,ActiveEnterTimestampMonotonic'))
    owner = run('busctl', '--user', 'call', 'org.freedesktop.DBus', '/org/freedesktop/DBus',
                'org.freedesktop.DBus', 'GetConnectionUnixProcessID', 's', BUS)
    stamp = resumed(display_log.read_text(encoding='utf-8', errors='replace'),
                    int(show.get('ActiveEnterTimestampMonotonic') or 0) * 1000)
    offset = time.time() - time.monotonic_ns() / 1e9
    return {'projecting': run('busctl', '--user', 'call', BUS, OBJECT, BUS + '1', 'GetState')
            .startswith('st "projecting" '),
            'owned_by_service': owner == f"u {show.get('MainPID')}",
            'resumed_epoch': None if stamp is None else round(offset + stamp / 1e9, 3)}


def observe(display_log: Path | None = None) -> dict:
    status, _, version = run('dpkg-query', '-W', '-f=${db:Status-Status} ${Version}', PACKAGE).partition(' ')
    surface = run('busctl', '--user', 'introspect', BUS, OBJECT, BUS + '1')
    owned = run('busctl', '--system', 'call', 'org.freedesktop.DBus', '/org/freedesktop/DBus',
                'org.freedesktop.DBus', 'NameHasOwner', 's', 'org.custom.AndroidAutoSystemHelper')
    settings = sudo('sha256sum', f'{CONFIG}/ap.conf', f'{CONFIG}/session.uid')
    return {
        'observed_utc': datetime.now(timezone.utc).isoformat(timespec='seconds'),
        'model': Path('/proc/device-tree/model').read_text(encoding='utf-8').rstrip('\0'),
        'version': version if status == 'installed' else '',
        'files_digest': digest(file_hashes(Path('/'), run('dpkg', '-L', PACKAGE).splitlines())),
        # Not the receiver pin: a wireless soak changes it for its own build.
        'config_digest': hashlib.sha256(settings.encode()).hexdigest() if settings else '',
        'receiver_sha256': run('sha256sum', EXECUTABLES[RECEIVER])[:64],
        'receiver_pin': sudo('cat', f'{CONFIG}/receiver.sha256'),
        'credential': credential(),
        'journald': journald(),
        'receiver_introspected': '.RegisterConsumer' in surface,
        'helper_on_bus': owned == 'b true',
        'services': {unit: service(unit) for unit in EXECUTABLES},
        'deploy': deployment(),
        'infotainment': infotainment(Path.home() / 'Desktop/infotainment'),
        'projection': projection(display_log) if display_log else None,
    }


def describe(seen: dict) -> list[str]:
    """The state in plain words, then one command for each thing that is wrong."""
    deploy, services = seen['deploy'], seen['services']
    lines = [f"Installed package: {seen['version'] or 'none, or not fully installed'}",
             *(f"{unit}: {info['ActiveState']}, {info['UnitFileState']}" for unit, info in services.items()),
             f"Rollback would restore: {deploy['rollback_to'] or 'nothing (no rollback is recorded)'}"]
    if not seen['version']:
        lines.append('FIX the package:  sudo dpkg --configure -a   (then deploy again)')
    elif deploy['version'] != seen['version']:
        lines.append('FIX the deploy record:  tools/deploy/aa-deploy.sh "$target" --adopt-installed '
                     'SHA256_OF_THE_INSTALLED_DEB')
    if seen['receiver_pin'] != seen['receiver_sha256']:
        lines.append(f'FIX the helper pin (it names another receiver):  {REPAIR_PIN}')
    if services[HELPER]['ActiveState'] != 'active':
        lines.append(f'FIX the helper:  sudo systemctl restart {HELPER}   (why: journalctl -b -u {HELPER})')
    receiver = services[RECEIVER]
    if receiver['ActiveState'] == 'failed' or receiver['running_sha256'] not in ('', seen['receiver_sha256']):
        lines.append(f'FIX the receiver service:  {RESTART}')
    return lines


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, help='write the observation to this file')
    parser.add_argument('--display-log', type=Path, help="the display's output, to prove that it draws pictures")
    args = parser.parse_args()
    if subprocess.run(['sudo', '-n', 'true'], capture_output=True, check=False).returncode:
        print('installed-probe: `sudo -n true` fails in this shell, so the state cannot be read. '
              'Use a normal terminal or SSH login. Nothing was changed.', file=sys.stderr)
        return 1
    seen = observe(args.display_log)
    print(*describe(seen), sep='\n')
    if args.out:
        temporary = args.out.with_suffix('.partial')
        temporary.write_text(json.dumps(seen, indent=2) + '\n', encoding='utf-8')
        temporary.replace(args.out)
        print('Wrote', args.out)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
