# SPDX-License-Identifier: GPL-3.0-or-later
"""Read-only target checks. Streamed to the session user's Python by run_installed."""
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import subprocess

HELPER = 'aa-system-helper.service'
RECEIVER = 'aa-receiver.service'
HELPER_BUS = 'org.custom.AndroidAutoSystemHelper'
BUS = 'org.custom.AndroidAutoReceiver'
OBJECT = '/org/custom/AndroidAutoReceiver'
LIMITS = {'SystemMaxUse': '256M', 'RuntimeMaxUse': '64M', 'MaxRetentionSec': '14day',
          'RateLimitIntervalSec': '30s', 'RateLimitBurst': '1000'}


def utc_now():
    return datetime.now(timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')


def run(*command):
    return subprocess.run(command, check=True, capture_output=True, text=True, timeout=30).stdout.strip()


def run_status(*command):
    proc = subprocess.run(command, capture_output=True, text=True, timeout=30)
    return proc.returncode, proc.stdout.strip()


def need(condition, code):
    if not condition:
        raise ValueError(code)


def parse_journald_limits(config):
    values = {}
    section = ''
    for line in config.splitlines():
        line = line.strip()
        if line.startswith('['):
            section = line
        elif section == '[Journal]' and '=' in line:
            key, value = line.split('=', 1)
            values[key.strip()] = value.strip()
    return {k: values.get(k, '') for k in LIMITS}


def retention(config):
    observed = parse_journald_limits(config)
    need(all(observed.get(k) == v for k, v in LIMITS.items()), 'journal limits')
    return observed


def _expand_hu_key_path(raw):
    home = str(Path.home())
    expanded = raw.replace('%h', home)
    return Path(expanded)


def validate_receiver_dropins(dropin_paths_str):
    """Allow only user drop-ins that set Environment=HU_KEY_PATH=...; never return the path value."""
    paths = [p for p in dropin_paths_str.split() if p]
    if not paths:
        return 'none', None
    allowed_dir = (Path.home() / '.config/systemd/user/aa-receiver.service.d').resolve()
    hu_path = None
    for raw_path in paths:
        p = Path(raw_path).resolve()
        need(p.parent == allowed_dir and p.suffix == '.conf' and p.is_file(),
             'disallowed receiver drop-in path')
        section = ''
        found_in_file = False
        for raw_line in p.read_text(encoding='utf-8').splitlines():
            line = raw_line.strip()
            if not line or line.startswith('#') or line.startswith(';'):
                continue
            if line.startswith('[') and line.endswith(']'):
                section = line
                need(section == '[Service]', 'disallowed receiver drop-in section')
                continue
            need(section == '[Service]' and '=' in line, 'disallowed receiver drop-in directive')
            key, value = (part.strip() for part in line.split('=', 1))
            need(key == 'Environment', 'disallowed receiver drop-in key')
            tokens = shlex.split(value)
            need(len(tokens) == 1 and tokens[0].startswith('HU_KEY_PATH='),
                 'disallowed receiver drop-in environment')
            val = tokens[0].split('=', 1)[1]
            need(bool(val), 'empty HU_KEY_PATH')
            hu_path = _expand_hu_key_path(val)
            found_in_file = True
        need(found_in_file, 'empty receiver drop-in')
    return 'hu_key_path_only', hu_path


def check_credentials():
    """Preflight: require a valid HU_KEY_PATH drop-in pointing to a readable regular file."""
    dropin_dir = Path.home() / '.config/systemd/user/aa-receiver.service.d'
    confs = sorted(str(p) for p in dropin_dir.glob('*.conf')) if dropin_dir.is_dir() else []
    need(bool(confs), 'missing HU_KEY_PATH drop-in (configure ~/.config/systemd/user/aa-receiver.service.d/*.conf)')
    policy, hu_path = validate_receiver_dropins(' '.join(confs))
    need(policy == 'hu_key_path_only' and hu_path is not None, 'invalid HU_KEY_PATH drop-in')
    need(hu_path.is_file() and os.access(hu_path, os.R_OK), 'HU_KEY_PATH file missing or unreadable')
    return {'credential_dropin': policy, 'credential_readable': True}


def capture_state():
    rc, pkg_out = run_status('dpkg-query', '-W', '-f=${db:Status-Status} ${Version}', 'android-auto-receiver')
    version = pkg_out.split()[1] if rc == 0 and pkg_out.startswith('installed ') else None
    services = {}
    for name in (HELPER, RECEIVER):
        ctl = ['systemctl', *(['--user'] if name == RECEIVER else [])]
        _, active = run_status(*ctl, 'is-active', name)
        _, enabled = run_status(*ctl, 'is-enabled', name)
        services[name] = {'active': active or 'unknown', 'enabled': enabled or 'unknown'}
    return {'package_version': version, 'services': services, 'observed_at_utc': utc_now()}


def service(name, executable):
    user = name == RECEIVER
    ctl = ['systemctl', *(['--user'] if user else [])]
    active = run(*ctl, 'is-active', name)
    need(active == 'active', 'inactive service')
    run(*ctl, 'status', '--no-pager', '--lines=0', name)
    props = dict(line.split('=', 1) for line in run(
        *ctl, 'show', name, '-p', 'FragmentPath,DropInPaths,NeedDaemonReload,MainPID,'
        'LimitCORE,LimitCORESoft,Restart,ActiveEnterTimestamp').splitlines())
    unit = Path('/usr/lib/systemd', 'user' if user else 'system', name)
    need(props['FragmentPath'] == str(unit) and props['NeedDaemonReload'] == 'no',
         'shadowed or stale service')
    if user:
        dropin_policy, hu_path = validate_receiver_dropins(props['DropInPaths'])
        if hu_path is not None:
            need(hu_path.is_file() and os.access(hu_path, os.R_OK), 'HU_KEY_PATH unreadable')
    else:
        need(not props['DropInPaths'], 'shadowed or stale service')
        dropin_policy = 'none'
    need(props['Restart'] == 'on-failure', 'supervision')
    need(props['LimitCORE'] == props['LimitCORESoft'] == '0', 'core limits')
    pid = int(props['MainPID'])
    exe_path = run('sudo', '-n', 'readlink', f'/proc/{pid}/exe') if pid > 0 else ''
    need(pid > 0 and exe_path == executable, 'service image')
    exe_sha = run('sudo', '-n', 'sha256sum', f'/proc/{pid}/exe').split()[0]
    file_sha = run('sha256sum', executable).split()[0]
    need(exe_sha == file_sha, 'stale process')
    journal = ['journalctl', '--user'] if user else ['sudo', '-n', 'journalctl']
    logs = run(*journal, '-b', '-u', name, '--no-pager', '-n', '5', '-o', 'json')
    log_seen = any(json.loads(line).get('MESSAGE') for line in logs.splitlines())
    need(log_seen, 'missing logs')
    unit_sha = run('sha256sum', unit).split()[0]
    return {
        'active': active,
        'fragment_path': props['FragmentPath'],
        'dropin_policy': dropin_policy,
        'need_daemon_reload': props['NeedDaemonReload'],
        'restart': props['Restart'],
        'limit_core': props['LimitCORE'],
        'limit_core_soft': props['LimitCORESoft'],
        'main_pid': pid,
        'exe_path': exe_path,
        'exe_sha256': exe_sha,
        'file_sha256': file_sha,
        'unit_sha256': unit_sha,
        'log_seen': log_seen,
    }


def probe():
    model = Path('/proc/device-tree/model').read_bytes().rstrip(b'\0').decode()
    arch = os.uname().machine
    need('Jetson' in model and arch == 'aarch64', 'target')
    services = {
        HELPER: service(HELPER, '/usr/libexec/aa-system-helper'),
        RECEIVER: service(RECEIVER, '/usr/bin/aa-wireless-receiver'),
    }
    helper_owned = run('busctl', '--system', 'call', 'org.freedesktop.DBus',
                       '/org/freedesktop/DBus', 'org.freedesktop.DBus',
                       'NameHasOwner', 's', HELPER_BUS) == 'b true'
    need(helper_owned, 'helper bus name')
    surface = run('busctl', '--user', 'introspect', BUS, OBJECT, BUS + '1')
    introspected = BUS + '1' in surface and '.GetState' in surface and '.RegisterConsumer' in surface
    need(introspected, 'receiver introspection')
    journal_limits = retention(run('systemd-analyze', 'cat-config', 'systemd/journald.conf'))
    journald_active = run('systemctl', 'is-active', 'systemd-journald') == 'active'
    need(journald_active, 'journald')
    need(bool(run('sudo', '-n', 'journalctl', '--disk-usage')), 'journal usage')
    config = Path('/etc/android-auto-receiver')
    pin = run('sudo', '-n', 'cat', config / 'receiver.sha256')
    receiver_sha = run('sha256sum', '/usr/bin/aa-wireless-receiver').split()[0]
    need(pin == receiver_sha, 'receiver pin')
    settings = run('sudo', '-n', 'sha256sum', config / 'ap.conf', config / 'session.uid',
                   config / 'receiver.sha256')
    version_line = run('dpkg-query', '-W', '-f=${db:Status-Status} ${Version}', 'android-auto-receiver')
    need(version_line.startswith('installed '), 'package status')
    return {
        'model': model,
        'arch': arch,
        'version': version_line.split()[1],
        'configuration_digest': hashlib.sha256(settings.encode()).hexdigest(),
        'receiver_sha256': receiver_sha,
        'receiver_pin_sha256': pin,
        'services': services,
        'dbus': {
            'helper_name_owned': helper_owned,
            'receiver_introspected': introspected,
        },
        'journald': {
            'active': journald_active,
            'limits': journal_limits,
        },
        'observed_at_utc': utc_now(),
    }


def _parse_busctl_str_dict(output):
    # busctl --json=short returns {"type":"a{ss}","data":[{...}]}
    parsed = json.loads(output)
    data = parsed.get('data')
    need(isinstance(data, list) and len(data) == 1 and isinstance(data[0], dict), 'video settings')
    return data[0]


def projecting(expected_executable='/usr/bin/aa-wireless-receiver', since_epoch=None):
    state = run('busctl', '--user', 'call', BUS, OBJECT, BUS + '1', 'GetState')
    match = re.fullmatch(r'st "projecting" ([1-9][0-9]*)', state)
    need(match is not None, 'projection state')
    token = match.group(1)

    owner_out = run('busctl', '--user', 'call', 'org.freedesktop.DBus',
                    '/org/freedesktop/DBus', 'org.freedesktop.DBus',
                    'GetConnectionUnixProcessID', 's', BUS)
    pid_match = re.fullmatch(r'u ([1-9][0-9]*)', owner_out)
    need(pid_match is not None, 'bus owner pid')
    owner_pid = int(pid_match.group(1))
    owner_exe = run('sudo', '-n', 'readlink', f'/proc/{owner_pid}/exe')
    need(owner_exe == expected_executable, 'bus owner image')
    owner_sha = run('sudo', '-n', 'sha256sum', f'/proc/{owner_pid}/exe').split()[0]
    file_sha = run('sha256sum', expected_executable).split()[0]
    need(owner_sha == file_sha, 'bus owner stale')

    settings_raw = run('busctl', '--user', '--json=short', 'call', BUS, OBJECT,
                       BUS + '1', 'GetVideoSettings')
    settings = _parse_busctl_str_dict(settings_raw)
    need(settings.get('projection') == token, 'projection token mismatch')
    need(settings.get('profile.status') == 'selected', 'no active phone session')
    effective_path = settings.get('effective.path', '')
    effective_profile = settings.get('effective.profile', '')
    need(bool(effective_path) and bool(effective_profile), 'no presented video path or profile')

    jcmd = ['journalctl', '--user', '-b', '-u', RECEIVER, '--no-pager', '-n', '20', '-o', 'json']
    if since_epoch is not None:
        jcmd.extend(['--since', f'@{int(since_epoch)}'])
    logs = run(*jcmd)
    log_seen = any(json.loads(line).get('MESSAGE') for line in logs.splitlines())
    need(log_seen, 'no post-rollback projection log')

    return {
        'owner_pid': owner_pid,
        'owner_exe': owner_exe,
        'owner_sha256': owner_sha,
        'projection_token': int(token),
        'effective_path': effective_path,
        'effective_profile': effective_profile,
        'profile_status': settings['profile.status'],
        'log_seen': log_seen,
        'observed_at_utc': utc_now(),
    }
