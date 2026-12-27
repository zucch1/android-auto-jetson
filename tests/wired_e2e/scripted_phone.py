# SPDX-License-Identifier: GPL-3.0-or-later
"""External consumer of aa-scripted-phone on a private bus and null sink."""
import array
import json
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import time

import dbus

NAME = 'org.custom.ScriptedConsumer'
ROOT = Path(os.environ['XDG_RUNTIME_DIR'])


def connect(name):
    client = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    client.settimeout(2)
    client.connect(str(ROOT / name))
    if name == 'video':
        limits = client.recv(32)
        assert limits.startswith(b'AAL1')
        client.sendall(limits)
    return client


def picture(video):
    data = bytearray()
    while True:
        packet = video.recv(65536)
        assert packet.startswith(b'AAV1')
        flags, _, index, count = struct.unpack_from('!IQII', packet, 8)
        assert flags == 1 and index < count
        data.extend(packet[56:])
        if index + 1 == count:
            break
    assert len(data) > 1000 and Path(sys.argv[2]).read_bytes().startswith(data)


def quiet(video):
    video.settimeout(.15)
    try:
        deadline = time.monotonic() + 1
        while video.recv(65536):
            assert time.monotonic() < deadline
        raise AssertionError('video closed')
    except TimeoutError:
        video.settimeout(2)


def touch(phone, token=0):
    with connect('input') as sender:
        if token:
            sender.sendall(struct.pack('!4sHHIQI', b'AAI1', 1, 24, 3, token, 0))
        sender.sendall(struct.pack('!4sHHIIII', b'AAI1', 1, 24, 2, 815, 312, 0))
        assert select.select([phone.stdout], [], [], 2)[0]
        assert json.loads(phone.stdout.readline()) == dict(event='touch', action='down', x=815, y=312)
    if token:
        # The sender left mid-press, so the phone gets the finger-up (#521).
        assert select.select([phone.stdout], [], [], 2)[0]
        assert json.loads(phone.stdout.readline()) == dict(event='touch', action='up', x=815, y=312)


def sound(*, silent=False):
    with subprocess.Popen(['parec', '-d', 'scripted.monitor', '--raw', '--channels=1',
                           '--format=s16le', '--rate=48000'], stdout=subprocess.PIPE) as capture:
        try:
            # Startup can include Pulse preroll. Require a sustained tone
            # in a half-second window, even when checking a cold start.
            # Check a longer interval for silence so preroll cannot mask
            # a receiver that incorrectly starts playing before admission.
            for _ in range(3 if silent else 6):
                samples = array.array('h', capture.stdout.read(48000))
                assert len(samples) == 24000
                if silent:
                    assert not any(samples)
                    continue
                crossings = sum(a <= 0 < b for a, b in zip(samples, samples[1:]))
                if max(samples) > 1000 and 175 < crossings < 280:
                    return
            if not silent:
                raise AssertionError('missing sustained 500 Hz tone')
        finally:
            capture.terminate()


def standalone_startup(api, owner):
    api.SetProjectionMode('projection_ready')
    api.StartProjection()
    assert api.GetState() == ('projecting', owner)
    sound(silent=True)

    # The UI owns only the video socket. Kill it without a clean disconnect.
    with subprocess.Popen([sys.executable, __file__, '--ui', sys.argv[2]],
                          stdout=subprocess.PIPE) as ui:
        try:
            assert ui.stdout.readline() == b'picture\n'
            sound()
            assert ui.poll() is None
        finally:
            ui.kill()
            ui.wait()
    assert api.GetState() == ('projecting', owner)
    sound()
    with connect('video') as replacement:
        picture(replacement)
    api.StopProjection()

    # An explicit visibility choice also admits negotiation without a UI.
    api.StartProjection()
    api.SetScreenVisible(False)
    sound()


def exercise(phone, managed):
    assert json.loads(phone.stdout.readline())['event'] == 'ready'
    bus = dbus.SessionBus(private=True)
    bus.request_name(NAME)
    receiver = bus.get_object('org.custom.AndroidAutoReceiver', '/org/custom/AndroidAutoReceiver',
                              introspect=False)
    api = dbus.Interface(receiver, 'org.custom.AndroidAutoReceiver1')
    owner = api.RegisterConsumer(NAME)
    caps = api.GetExtendedCapabilities()
    assert caps['resources.mode'] == ('managed' if managed else 'standalone')
    assert caps['display.live_margins.wired'] == 'next_session'

    assert api.SetContentMargins(*map(dbus.UInt32, [1280, 720, 0, 80, 0, 0])) == 'next_session'
    if managed:
        resources = api.GetResources()
        incarnation = dbus.UInt64(resources['incarnation'])
        api.ResumeGrants(incarnation, dbus.UInt64(resources['barrier']))
        attached, = api.ListAttachedPhones()
        api.StartSession(incarnation, 'wired', dbus.UInt64(attached['phone_id']))
    else:
        standalone_startup(api, owner)
    assert api.GetState() == ('projecting', owner)
    geometry = api.GetContentMarginsStatus()
    assert geometry['width'] == '1280' and geometry['bottom'] == '80'
    with connect('video') as video:
        token = 0
        quiet(video)
        if managed:
            grant = api.GrantResource(incarnation, 'screen', dbus.UInt64(0), dbus.UInt64(0),
                                      dbus.Dictionary(signature='ss'))
        else:
            api.SetScreenVisible(True)
        picture(video)
        if managed:
            opened = api.GetResources()
            token = int(opened['screen.open_token'])
            assert token
        touch(phone, token)
        if not managed:
            sound()
        assert api.SetContentMargins(*map(dbus.UInt32, [1280, 720, 0, 60, 0, 0])) == 'restart_required'
        assert api.GetContentMarginsStatus()['bottom'] == '80'
        api.SetScreenVisible(False)
        quiet(video)
        assert api.GetState() == ('projecting', owner)
        if not managed:
            sound()
        api.SetScreenVisible(True)
        picture(video)
        if managed:
            reopened = int(api.GetResources()['screen.open_token'])
            assert reopened and reopened != token
            touch(phone, reopened)
            token = reopened
    if managed:
        with connect('video') as replacement:
            quiet(replacement)
            assert api.GetResources()['screen.gate'] == 'closed'
            api.ConfirmScreenRetired(incarnation, grant, dbus.UInt64(opened['screen.attachment']))
            picture(replacement)
            new = int(api.GetResources()['screen.open_token'])
            assert new and new != token
            with connect('input') as stale:
                stale.sendall(struct.pack('!4sHHIQI', b'AAI1', 1, 24, 3, token, 0))
                assert not stale.recv(24)
            touch(phone, new)
            assert api.GetState() == ('projecting', owner)
            attachment = dbus.UInt64(api.GetResources()['screen.attachment'])
            api.ReleaseAll(incarnation, dbus.UInt32(3000), 'sleep')
        api.ConfirmScreenRetired(incarnation, grant, attachment)
        assert api.GetResources()['barrier.outcome'] == 'released'
    else:
        api.StopProjection()
        api.StartProjection()
        assert api.GetContentMarginsStatus()['bottom'] == '60'
        api.StopProjection()
    assert api.GetState() == ('stopped', owner)
    bus.close()


if sys.argv[1] == '--ui':
    with connect('video') as screen:
        screen.settimeout(10)
        picture(screen)
        screen.settimeout(2)
        print('picture', flush=True)
        while screen.recv(65536):
            pass
    sys.exit(1)


for managed in (False, True):
    with subprocess.Popen([*sys.argv[1:], ROOT / 'video', ROOT / 'input',
                           *([NAME] if managed else [])], stdout=subprocess.PIPE) as phone:
        try:
            exercise(phone, managed)
        finally:
            phone.terminate()
            phone.wait(timeout=5)
        assert phone.returncode == 0
