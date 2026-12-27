# SPDX-License-Identifier: GPL-3.0-or-later
"""Read-only target checks. Streamed to the session user's Python by run_installed."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

HELPER = 'aa-system-helper.service'
RECEIVER = 'aa-receiver.service'
HELPER_BUS = 'org.custom.AndroidAutoSystemHelper'
BUS = 'org.custom.AndroidAutoReceiver'
OBJECT = '/org/custom/AndroidAutoReceiver'
LIMITS = {'SystemMaxUse': '256M', 'RuntimeMaxUse': '64M', 'MaxRetentionSec': '14day',
          'RateLimitIntervalSec': '30s', 'RateLimitBurst': '1000'}


def run(*command):
    return subprocess.run(command, check=True, capture_output=True, text=True, timeout=30).stdout.strip()


def need(condition, code):
    if not condition:
        raise ValueError(code)


def retention(config):
    values = {}
    section = ''
    for line in config.splitlines():
        line = line.strip()
        if line.startswith('['):
            section = line
        elif section == '[Journal]' and '=' in line:
            key, value = line.split('=', 1)
            values[key.strip()] = value.strip()
    need(all(values.get(k) == v for k, v in LIMITS.items()), 'journal limits')


def service(name, executable):
    user = name == RECEIVER
    ctl = ['systemctl', *(['--user'] if user else [])]
    need(run(*ctl, 'is-active', name) == 'active', 'inactive service')
    run(*ctl, 'status', '--no-pager', '--lines=0', name)
    props = dict(line.split('=', 1) for line in run(
        *ctl, 'show', name, '-p', 'FragmentPath,DropInPaths,NeedDaemonReload,MainPID,'
        'LimitCORE,LimitCORESoft,Restart,ActiveEnterTimestamp').splitlines())
    unit = Path('/usr/lib/systemd', 'user' if user else 'system', name)
    need(props['FragmentPath'] == str(unit) and not props['DropInPaths']
         and props['NeedDaemonReload'] == 'no', 'shadowed or stale service')
    need(props['Restart'] == 'on-failure', 'supervision')
    need(props['LimitCORE'] == props['LimitCORESoft'] == '0', 'core limits')
    pid = props['MainPID']
    need(int(pid) > 0 and run('sudo', '-n', 'readlink', f'/proc/{pid}/exe') == executable,
         'service image')
    need(run('sudo', '-n', 'sha256sum', f'/proc/{pid}/exe').split()[0] ==
         run('sha256sum', executable).split()[0], 'stale process')
    journal = ['journalctl', '--user'] if user else ['sudo', '-n', 'journalctl']
    logs = run(*journal, '-b', '-u', name, '--no-pager', '-n', '5', '-o', 'json')
    need(any(json.loads(line).get('MESSAGE') for line in logs.splitlines()), 'missing logs')
    return run('sha256sum', unit).split()[0]


def probe():
    model = Path('/proc/device-tree/model').read_bytes().rstrip(b'\0').decode()
    need('Jetson' in model and os.uname().machine == 'aarch64', 'target')
    services = {HELPER: service(HELPER, '/usr/libexec/aa-system-helper'),
                RECEIVER: service(RECEIVER, '/usr/bin/aa-wireless-receiver')}
    # The helper deliberately omits org.freedesktop.DBus.Introspectable (docs/system-helper.md),
    # so verify its system-bus ownership alongside receiver introspection.
    helper_owned = run('busctl', '--system', 'call', 'org.freedesktop.DBus',
                       '/org/freedesktop/DBus', 'org.freedesktop.DBus',
                       'NameHasOwner', 's', HELPER_BUS)
    need(helper_owned == 'b true', 'helper bus name')
    surface = run('busctl', '--user', 'introspect', BUS, OBJECT, BUS + '1')
    need(BUS + '1' in surface and '.GetState' in surface and '.RegisterConsumer' in surface,
         'receiver introspection')
    retention(run('systemd-analyze', 'cat-config', 'systemd/journald.conf'))
    need(run('systemctl', 'is-active', 'systemd-journald') == 'active', 'journald')
    need(run('sudo', '-n', 'journalctl', '--disk-usage'), 'journal usage')
    config = Path('/etc/android-auto-receiver')
    pin = run('sudo', '-n', 'cat', config / 'receiver.sha256')
    need(pin == run('sha256sum', '/usr/bin/aa-wireless-receiver').split()[0], 'receiver pin')
    settings = run('sudo', '-n', 'sha256sum', config / 'ap.conf', config / 'session.uid',
                   config / 'receiver.sha256')
    version = run('dpkg-query', '-W', '-f=${db:Status-Status} ${Version}', 'android-auto-receiver')
    need(version.startswith('installed '), 'package status')
    return dict(model=model, services=services, version=version.split()[1],
                configuration_digest=hashlib.sha256(settings.encode()).hexdigest())


def projecting():
    state = run('busctl', '--user', 'call', BUS, OBJECT, BUS + '1', 'GetState')
    need(re.fullmatch(r'st "projecting" [1-9][0-9]*', state), 'projection')
