# SPDX-License-Identifier: GPL-3.0-or-later
"""A controller and an audiod for aa-scripted-phone, written from docs/audio-handoff.md alone.

Needs a private session bus. Opens no sound device.
"""
import array
import contextlib
import ctypes
import json
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

import dbus
from dbus.mainloop.glib import DBusGMainLoop

NAME = 'org.custom.ScriptedConsumer'
PHONE, FIXTURE, GRANTOR, CONSUMER = (sys.argv + 4 * [None])[1:5]
RECEIVER = 'org.custom.AndroidAutoReceiver1'
HEADER = struct.Struct('<BBBBIHHI7QII')
ATTACH = struct.Struct('<BBHI5Q')
POSITION = struct.Struct('<BBBBI9Q')
TONES = {1: 500, 2: 1000, 3: 2000}
ROLES = {1: 'media', 2: 'guidance', 3: 'system'}
TERMS = {'capacity_ms': '2000', 'idle_hold_ms': '60'}
u32, u64 = dbus.UInt32, dbus.UInt64
GLIB = ctypes.CDLL('libglib-2.0.so.0')  # dbus-python brings it, python3-gi would be one more package


def wait(done, what, limit=5):
    end = time.monotonic() + limit
    while time.monotonic() < end:
        if value := done():
            return value
        time.sleep(.01)
    raise AssertionError(f'no {what}')


class Audiod:
    """Plays everything 60 ms after it came, into nothing."""

    def __init__(self, fd, ids, payload):
        self.socket = socket.socket(fileno=fd)
        self.ids, self.payload = ids, payload
        self.sent = self.read = 0
        self.streams, self.samples = {}, {role: array.array('h') for role in ROLES}
        self.error, self.ending = None, None
        self.stalled = False  # reads nothing and says nothing
        self.write(ATTACH, 3, 16, 0, payload, 1, *ids, 0)
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def write(self, layout, *fields):
        try:
            # After a stall the reports come in a burst, and the socket does not block.
            assert select.select([], [self.socket], [], 2)[1], 'AA reads no reports'
            self.socket.sendall(layout.pack(*fields))
        except (BrokenPipeError, ConnectionResetError):
            return  # AA is gone. What it sent before is still to be read.
        self.sent += 1

    def run(self):
        try:
            while self.ending != 'killed':
                if self.stalled:
                    time.sleep(.01)
                    continue
                if select.select([self.socket], [], [], .02)[0] and not self.take():
                    break
                self.report(time.monotonic_ns())
            if self.ending != 'killed':
                self.settle()
        except Exception as error:  # the test thread reports it
            self.error = error
        self.socket.close()

    def take(self):
        try:
            data = self.socket.recv(8273)
        except ConnectionResetError:
            return True  # once, if AA closed with our reports unread (§3): read on
        if not data:
            return False
        (version, kind, role, flags, rate, channels, bits, frames, sequence, stream, delivery, first,
         epoch, content, stamp, reason, span) = HEADER.unpack_from(data)
        self.read += 1
        assert (version, bits, sequence) == (3, 16, self.read)
        assert (rate, channels) == ((48000, 2) if role == 1 else (16000, 1))
        assert len(data) == 80 + frames * channels * 2 <= 80 + self.payload
        if kind == 1:
            assert stream not in self.streams
            self.streams[stream] = dict(role=role, frames=0, presented=0, epoch=epoch, end=0, due=[], final=False)
            self.streams[stream]['content'] = content
            return True
        current = self.streams[stream]
        assert current['role'] == role and first == current['frames'] and not current['end']
        if kind == 3:
            current['end'] = reason
            return True
        assert kind == 2 and frames and flags & 1 and epoch == current['epoch']
        assert content == current['content'] and stamp
        current['content'] += span
        current['frames'] += frames
        current['due'].append((time.monotonic_ns() + 60_000_000, current['frames']))
        pcm = array.array('h', data[80:])
        self.samples[role].extend(pcm[::channels])
        return True

    def report(self, now):
        for stream, s in self.streams.items():
            if s['final']:
                continue
            while s['due'] and s['due'][0][0] <= now:
                s['presented'] = s['due'].pop(0)[1]
            final = bool(s['end']) and s['presented'] == s['frames']
            seen = s['presented'] > 0
            self.write(POSITION, 3, 17, s['role'], seen | final << 1, int(seen), self.sent + 1, stream, s['frames'],
                       s['presented'], 0, 1, now if seen else 0, now + 100_000_000 if seen else 0, 0)
            s['final'] = final

    def settle(self):
        """After EOF: what has not played is cancelled."""
        for stream, s in self.streams.items():
            if not s['final']:
                self.write(POSITION, 3, 17, s['role'], 2, 0, self.sent + 1, stream, s['frames'], s['presented'],
                           s['frames'] - s['presented'], 1, 0, 0, 0)

    def finish(self):
        self.thread.join(5)
        assert not self.thread.is_alive()
        if self.error:
            raise self.error

    def kill(self):
        self.ending = 'killed'
        self.finish()

    def ends(self, role):
        return [s['end'] for s in self.streams.values() if s['role'] == role and s['end']]

    def tone(self, role):
        samples = self.samples[role]
        crossings = sum(a <= 0 < b for a, b in zip(samples, samples[1:]))
        return crossings * (48000 if role == 1 else 16000) / max(len(samples), 1)


class Phone:
    def __init__(self, folder, name):
        self.process = subprocess.Popen([PHONE, FIXTURE, folder / 'video', folder / 'input', name],
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.events = []
        threading.Thread(target=self.listen, daemon=True).start()
        self.event('ready')

    def listen(self):
        for line in self.process.stdout:
            self.events.append(json.loads(line))

    def event(self, name):
        found = wait(lambda: next((e for e in self.events if e['event'] == name), None), f'{name} event')
        self.events.remove(found)
        return found

    def tell(self, command, ok=True):
        self.process.stdin.write(command + '\n')
        self.process.stdin.flush()
        self.event('ok' if ok else 'error')

    def counts(self):
        self.tell('counts')
        return self.event('counts')

    def stop(self):
        assert self.process.poll() is None, 'the phone stopped by itself'
        self.process.terminate()
        assert self.process.wait(5) == 0


class Controller:
    def __init__(self, name=NAME):
        loop = DBusGMainLoop()
        self.bus = dbus.SessionBus(private=True, mainloop=loop)
        self.bus.request_name(name)
        receiver = self.bus.get_object('org.custom.AndroidAutoReceiver', '/org/custom/AndroidAutoReceiver',
                                       introspect=False)
        self.api = dbus.Interface(receiver, RECEIVER)
        self.signals = []
        for member in ('AudioStateChanged', 'AudioFocusRequested'):
            self.bus.add_signal_receiver(lambda *values, member=member: self.signals.append((member, *values)),
                                         signal_name=member, dbus_interface=RECEIVER)
        self.registration = self.api.RegisterConsumer(name)
        caps = self.api.GetExtendedCapabilities()
        assert caps['audio.handoff.draft'] == '2' and caps['audio.handoff.video'] == 'idle'
        self.incarnation = u64(int(caps['resources.incarnation']))
        self.resume()

    def resume(self):
        self.api.ResumeGrants(self.incarnation, u64(int(self.api.GetResources()['barrier'])))

    def start(self):
        attached, = self.api.ListAttachedPhones()
        self.api.StartSession(self.incarnation, 'wired', u64(int(attached['phone_id'])))

    def signal(self, member, match):
        def find():
            while GLIB.g_main_context_iteration(None, 0):
                pass
            return next((s for s in self.signals if s[0] == member and match(s[1:])), None)
        found = wait(find, member)
        self.signals.remove(found)
        return found[1:]

    def grant(self):
        return self.api.GrantResource(self.incarnation, 'audio', u64(0), u64(0), dbus.Dictionary(TERMS, signature='ss'))

    def session(self):
        return wait(lambda: int(self.api.GetResources()['audio.session']), 'audio session')

    def open(self, grant, session):
        fd, version, payload = self.api.OpenAudio(self.incarnation, grant, u64(session), u32(3), u32(4096))
        assert (version, payload) == (3, 4096)
        # take() hands the only copy to audiod.
        return Audiod(fd.take(), (self.incarnation, grant, session), payload)

    def state(self):
        return self.api.GetResources()['audio.state']

    def totals(self, grant):
        return self.api.GetGrant(self.incarnation, 'audio', grant)

    def confirm(self, grant, session, proof='cancelled'):
        self.api.ConfirmAudioRetired(self.incarnation, grant, u64(session), proof)


def settled(totals):
    """§6.1 for a retired grant. Returns what was submitted per role."""
    for role in ROLES.values():
        assert int(totals[f'{role}.held']) == 0
        assert int(totals[f'{role}.submitted']) == sum(
            int(totals[f'{role}.{part}'])
            for part in ('presented', 'output_lost', 'unreported', 'aa_cancel', 'output_cancel')), totals
    return {role: int(totals[f'{role}.submitted']) for role in ROLES.values()}


@contextlib.contextmanager
def phone():
    with tempfile.TemporaryDirectory() as folder:
        running = Phone(Path(folder), NAME)
        try:
            yield running
            running.stop()
        finally:
            running.process.kill()


def refused(call, error):
    try:
        call()
    except dbus.DBusException as problem:
        assert problem.get_dbus_name() == f'{RECEIVER}.Error.{error}', problem
    else:
        raise AssertionError(f'expected {error}')


def receiver_dies():
    """AA's process ends with ATTACH and reports unread. Its last records still count."""
    aa, ours = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    span = 480 * 10**9 // 48000
    aa.send(HEADER.pack(3, 1, 1, 1, 48000, 2, 16, 0, 1, 1, 1, 0, 1, span, 1, 0, 0))
    for index in range(8):
        aa.send(HEADER.pack(3, 2, 1, 3, 48000, 2, 16, 480, index + 2, 1, index + 1, 480 * index, 1,
                            span * (index + 1), 1, 0, span) + bytes(1920))
    audiod = Audiod(ours.detach(), (1, 1, 1), 4096)
    aa.close()
    audiod.finish()
    assert audiod.streams[1]['frames'] == 8 * 480


def whole_life():
    with phone() as device:
        device.tell('counts', ok=False)  # no session yet
        controller = Controller()

        first = controller.grant()
        controller.start()
        session = controller.session()
        audiod = controller.open(first, session)
        refused(lambda: controller.api.OpenAudio(controller.incarnation, first, u64(session), u32(3), u32(4096)),
                'StaleState')
        controller.signal('AudioStateChanged', lambda s: s[4:] == ('flowing', 'attached'))

        # Three tones, and prompts that start and stop while the music goes on.
        wait(lambda: len(audiod.ends(2)) >= 1 and len(audiod.ends(3)) >= 2, 'prompts', 12)
        assert set(audiod.ends(2) + audiod.ends(3)) == {1} and not audiod.ends(1)
        for role, hertz in TONES.items():
            assert abs(audiod.tone(role) - hertz) < hertz / 50, (role, audiod.tone(role))

        # Focus: each request is answered once. Music follows, prompts don't.
        for command, kind in (('gain', 1), ('transient', 2), ('duck', 3)):
            device.tell(f'focus {command}')
            request = controller.signal('AudioFocusRequested', lambda s: s[5] == kind)
            assert request[:4] == (controller.incarnation, controller.registration, session, first)
            assert request[6] == 'unknown'
            controller.api.ReplyAudioFocus(controller.incarnation, controller.registration, u64(session), first,
                                           request[4], u32(1))
            assert device.event('audio_focus') == {'event': 'audio_focus', 'state': 1, 'unsolicited': False}
        # A controller that needs a second: the phone asks three times, and that is one request.
        device.tell('focus gain')
        request = controller.signal('AudioFocusRequested', lambda s: s[5] == 1)
        time.sleep(1.2)
        controller.api.ReplyAudioFocus(controller.incarnation, controller.registration, u64(session), first,
                                       request[4], u32(1))
        assert device.event('audio_focus') == {'event': 'audio_focus', 'state': 1, 'unsolicited': False}
        assert controller.totals(first)['focus.requests'] == '4'
        device.tell('focus release')
        controller.signal('AudioFocusRequested', lambda s: s[5] == 4)
        assert device.event('audio_focus')['state'] == 3
        wait(lambda: audiod.ends(1) == [1], 'pause')
        controller.api.SetAudioFocus(controller.incarnation, first, u64(session), u32(1))
        assert device.event('audio_focus') == {'event': 'audio_focus', 'state': 1, 'unsolicited': True}
        music = lambda: any(s['role'] == 1 and not s['end'] for s in audiod.streams.values())  # noqa: E731
        time.sleep(.3)
        assert not music(), 'a gain is not enough after a loss'
        device.tell('play')

        # The phone's clock jumps: back starts a new epoch, forward is a suspected gap.
        wait(music, 'music again')
        device.tell('jump -500')
        wait(lambda: 4 in audiod.ends(1), 'END 4')
        wait(lambda: max(s['epoch'] for s in audiod.streams.values() if s['role'] == 1) == 2, 'epoch 2')
        time.sleep(.3)  # a prompt that is open has to speak on the new clock too, or the jumps add up for it
        device.tell('jump 300')
        wait(lambda: 5 in audiod.ends(1), 'END 5')
        assert int(controller.totals(first)['media.suspected']) >= 1

        # A stall the phone's own buffer covers loses nothing. A longer one does, in the phone.
        before = device.counts()['media']['lost']
        device.tell('stall 250')
        time.sleep(.6)
        assert device.counts()['media']['lost'] == before
        device.tell('stall 1000')
        time.sleep(1.3)
        assert device.counts()['media']['lost'] > before

        # A revoke keeps the session. Sound without a grant is acknowledged and counted.
        controller.api.RevokeResource(controller.incarnation, 'audio', first, u32(5000), 'other_app')
        assert device.event('audio_focus') == {'event': 'audio_focus', 'state': 5, 'unsolicited': True}
        audiod.finish()
        assert controller.state() == 'revoking'
        controller.confirm(first, session)
        controller.confirm(first, session)
        assert controller.totals(first)['state'] == 'released'
        settled(controller.totals(first))
        device.tell('prompt system')
        wait(lambda: int(controller.api.GetResources()['audio.ungranted.system']) > 0, 'ungranted sound')

        # Granted again: music plays by itself once it is given the focus.
        second = controller.grant()
        audiod = controller.open(second, session)
        controller.api.SetAudioFocus(controller.incarnation, second, u64(session), u32(1))
        device.event('audio_focus')
        wait(lambda: len(audiod.samples[1]) > 48000, 'sound of the second grant')

        # audiod dies, and the grant is revoked.
        audiod.kill()
        controller.signal('AudioStateChanged', lambda s: s[4:] == ('eof', 'eof'))
        controller.api.RevokeResource(controller.incarnation, 'audio', second, u32(5000), 'other_app')
        device.event('audio_focus')
        controller.confirm(second, session)
        assert controller.totals(second)['state'] == 'released'
        settled(controller.totals(second))

        # The link drops and comes back: a new session under the same grant.
        third = controller.grant()
        audiod = controller.open(third, session)
        wait(lambda: audiod.streams, 'sound of the third grant')
        device.tell('reconnect')
        audiod.finish()
        assert all(s['end'] in (1, 3) for s in audiod.streams.values())
        controller.confirm(third, session, 'drained')
        again = wait(lambda: controller.session() > session and controller.session(), 'new session')
        wait(lambda: controller.state() == 'granted', 'the grant back')
        audiod = controller.open(third, again)
        wait(lambda: len(audiod.samples[1]) > 48000, 'sound of the new session')

        # Sleep.
        controller.api.ReleaseAll(controller.incarnation, u32(5000), 'sleep')
        audiod.finish()
        controller.confirm(third, again)
        resources = controller.api.GetResources()
        assert resources['barrier.outcome'] == controller.totals(third)['state'] == 'released', resources
        settled(controller.totals(third))
        assert controller.api.GetState()[0] == 'stopped'
        controller.bus.close()


def picture(video):
    while (packet := video.recv(65536)).startswith(b'AAV1'):
        index, count = struct.unpack_from('!II', packet, 20)
        if index + 1 == count:
            return
    raise AssertionError('no picture')


def screen_across_sessions():
    """A reconnect with the screen up and sound running."""
    with phone() as device:
        controller = Controller()
        api, incarnation = controller.api, controller.incarnation
        grant = controller.grant()
        controller.start()
        session = controller.session()
        audiod = controller.open(grant, session)
        folder = device.process.args[2].parent

        def attach():
            video = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            video.settimeout(5)
            video.connect(str(folder / 'video'))
            video.sendall(video.recv(32))
            return video

        with attach() as video:
            screen = api.GrantResource(incarnation, 'screen', u64(0), u64(0), dbus.Dictionary(signature='ss'))
            picture(video)
            attachment = api.GetResources()['screen.attachment']
            wait(lambda: audiod.samples[1], 'sound')
            device.tell('reconnect')
        audiod.finish()
        controller.confirm(grant, session)
        api.ConfirmScreenRetired(incarnation, screen, u64(int(attachment)))
        with attach() as video:
            picture(video)
            again = controller.session()
            assert again == session + 1
            wait(lambda: controller.state() == 'granted', 'the grant back')
            audiod = controller.open(grant, again)
            wait(lambda: audiod.samples[1], 'sound again')
            # Hiding the screen leaves the sound alone.
            api.SetScreenVisible(False)
            heard = len(audiod.samples[1])
            wait(lambda: len(audiod.samples[1]) > heard + 24000, 'sound while hidden')
        api.StopProjection()
        audiod.finish()
        controller.confirm(grant, again)
        controller.bus.close()


def every_frame():
    """The phone's own count, against the grants and the ungranted frames."""
    with phone() as device:
        controller = Controller()
        controller.start()
        session = controller.session()
        time.sleep(.5)  # nobody has granted anything yet
        submitted = dict.fromkeys(ROLES.values(), 0)
        for _ in range(3):
            grant = controller.grant()
            audiod = controller.open(grant, session)
            controller.api.SetAudioFocus(controller.incarnation, grant, u64(session), u32(1))
            time.sleep(.7)
            controller.api.RevokeResource(controller.incarnation, 'audio', grant, u32(5000), 'other_app')
            audiod.finish()
            controller.confirm(grant, session)
            for role, frames in settled(controller.totals(grant)).items():
                submitted[role] += frames + int(controller.totals(grant)[f'{role}.overflow'])
        # Hold every voice still while both sides are read.
        device.tell('stall 2000')
        sent, resources = device.counts(), controller.api.GetResources()
        for role in ROLES.values():
            assert sent[role]['sent'] == submitted[role] + int(resources[f'audio.ungranted.{role}']) > 0, role
            assert sent[role]['outstanding'] == 0
        device.tell('jump 0', ok=False)
        device.tell('stall', ok=False)
        device.tell('dance', ok=False)
        controller.api.StopProjection()
        controller.bus.close()


def test_grantor():
    with phone() as device, subprocess.Popen([GRANTOR, '--consumer-name', NAME], stdin=subprocess.PIPE,
                                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as grantor:
        def ask(line, status='ok'):
            grantor.stdin.write(line + '\n')
            grantor.stdin.flush()
            answer = grantor.stdout.readline().split()
            assert answer[0] == status, (line, answer)
            return dict(word.split('=', 1) for word in answer if '=' in word)

        def signal(**fields):
            return wait(lambda: (s := ask('wait-signal 2000')).items() >= fields.items() and s, fields)

        def resources():
            return ask('resources')

        assert grantor.stdout.readline().startswith('ok registered')
        ask('resume')
        ask('grant audio', 'err')
        grant = ask('grant audio 0 0 capacity_ms=2000 idle_hold_ms=60')['grant']
        ask('start wired 7')
        session = wait(lambda: (s := resources()['audio.session']) != '0' and s, 'session')
        opened = ask(f'audio-open {grant} {session} {CONSUMER}')
        signal(member='AudioStateChanged', state='flowing')
        device.tell('focus gain')
        request = signal(member='AudioFocusRequested', type='1')['request']
        ask(f'audio-focus {grant} {session} 1 {request}')
        assert device.event('audio_focus')['state'] == 1
        ask(f'audio-focus {grant} {session} 1 {request}', 'err')  # answered already
        wait(lambda: int(ask(f'get-grant audio {grant}')['media.presented']) > 48000, 'played sound')
        ask(f'audio-confirm {grant} {session} drained', 'err')  # nothing has ended it
        assert int(ask(f'get-grant audio {grant}')['media.latency_max_ms']) > 0

        # Its audiod is killed. No copy of the endpoint is left here to hide that.
        os.kill(int(opened['pid']), 9)
        signal(member='AudioStateChanged', state='eof')
        ask(f'revoke audio {grant} 5000 other_app')
        ask(f'audio-confirm {grant} {session} cancelled')
        assert ask(f'get-grant audio {grant}')['state'] == 'released'
        settled(ask(f'get-grant audio {grant}'))

        grant = ask('grant audio 0 0 capacity_ms=2000 idle_hold_ms=60')['grant']
        ask(f'audio-open {grant} {session} /nonexistent', 'err')
        wait(lambda: resources()['audio.state'] == 'granted', 'a failed attempt')
        ask(f'audio-open {grant} {session} {CONSUMER} 120')
        ask(f'audio-focus {grant} {session} 1')
        wait(lambda: int(ask(f'get-grant audio {grant}')['media.presented']) > 48000, 'played sound')
        ask(f'revoke audio {grant} 5000 other_app')
        ask(f'audio-confirm {grant} {session} drained')
        wait(lambda: ask(f'get-grant audio {grant}')['state'] == 'released', 'release')
        settled(ask(f'get-grant audio {grant}'))
        grantor.stdin.write('quit\n')
        grantor.stdin.close()
        assert grantor.wait(5) == 0
        assert '"event":"drained"' in grantor.stderr.read().replace(' ', '')


if __name__ == '__main__':
    {'reset': receiver_dies, 'life': whole_life, 'frames': every_frame, 'screen': screen_across_sessions,
     'grantor': test_grantor}[sys.argv[5]]()
