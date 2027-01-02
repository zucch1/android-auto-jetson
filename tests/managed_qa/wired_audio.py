# SPDX-License-Identifier: GPL-3.0-or-later
"""Managed USB sound (#235) through the real bench supervisor and its real worker.

usage: wired_audio.py BIN_DIR PART, in a private session bus. Only the USB link is
scripted (tests/wired_e2e/scripted_link.cpp). No phone, no helper, no radio. Under
private_audio.sh there is a sound server, and AA must not appear in it. Otherwise
there is none, and a program that opened a sound output would fail.
"""
import contextlib
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

BIN, PART = Path(sys.argv[1]).resolve(), sys.argv[2]
sys.argv[1:] = []
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'wired_e2e'))
from scripted_audio import ROLES, Controller, settled, u32, u64, wait  # noqa: E402

PIPEWIRE = os.environ.get('PULSE_SINK') == 'scripted'  # private_audio.sh
GRANTOR = 'org.custom.AndroidAutoTestGrantor'  # the one controller the bench programs accept
IDENTITY = {'kind': 'wired', 'usb_vendor_id': '18d1', 'usb_product_id': '4ee1', 'usb_serial': 'TEST0001',
            'aoa_manufacturer': 'Android', 'aoa_model': 'Android Auto', 'aoa_serial': 'TEST0001',
            'port_context': '1-1'}


class Phone:
    """The scripted phone in the worker. Each worker brings a new one."""

    def __init__(self, listener):
        listener.settimeout(20)
        self.socket = listener.accept()[0]
        self.socket.settimeout(None)
        self.events = []
        threading.Thread(target=self.listen, daemon=True).start()
        self.event('ready')

    def listen(self):
        with contextlib.suppress(OSError):
            for line in self.socket.makefile():
                self.events.append(json.loads(line))

    def event(self, name):
        found = wait(lambda: next((e for e in self.events if e['event'] == name), None), f'{name} event')
        self.events.remove(found)
        return found

    def tell(self, command):
        self.socket.sendall((command + '\n').encode())

    def ask(self, command):
        self.tell(command)
        return self.event(command)

    def quiet(self, ms=3000):
        """Stops sending and returns what was sent. All of it has reached the worker by then."""
        self.tell(f'stall {ms}')
        time.sleep(.1)
        return {role: voice['sent'] for role, voice in self.ask('counts').items() if role in ROLES.values()}


class Bench:
    def __init__(self, folder):
        self.folder, self.phones = folder, []
        usb = folder / 'usb/1-1'
        usb.mkdir(parents=True)
        for name, value in (('serial', 'TEST0001'), ('idVendor', '18d1'), ('idProduct', '4ee1'),
                            ('bDeviceClass', '00')):
            (usb / name).write_text(value + '\n')
        subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-keyout', folder / 'key', '-out',
                        folder / 'cert', '-days', '2', '-subj', '/CN=test'], check=True, capture_output=True)
        pem = folder / 'hu.pem'
        pem.write_text((folder / 'cert').read_text() + (folder / 'key').read_text())
        pem.chmod(0o600)
        store = folder / 'store'
        store.mkdir(mode=0o700)
        (store / 'approved-phones.json').write_text(json.dumps(
            {'schema_version': 2, 'next_phone_id': 2, 'phones': [{'phone_id': 1, 'identity': IDENTITY}]}))
        (store / 'approved-phones.json').chmod(0o600)
        shutil.copy(BIN / 'aa-qa-receiver', folder / 'aa-qa-receiver')
        shutil.copy(BIN / 'aa_scripted_worker', folder / 'aa-qa-worker')
        self.listener = socket.socket(socket.AF_UNIX)
        self.listener.bind(str(folder / 'phone'))
        self.listener.listen()
        self.log = (folder / 'log').open('w+')
        self.process = subprocess.Popen(
            [folder / 'aa-qa-receiver', '--test-managed-usb=0', '--store-dir', store, '--pairing-only',
             '--video-socket', folder / 'v', '--input-socket', folder / 'i', '--duration-ms', '80000'],
            stdin=subprocess.DEVNULL, stdout=self.log, stderr=subprocess.STDOUT,
            env=dict(os.environ, XDG_RUNTIME_DIR=str(folder), HU_KEY_PATH=str(pem), AA_QA_USB_DEVICES=str(folder / 'usb'),
                     AA_SCRIPTED_PHONE=str(folder / 'phone'),
                     **({} if PIPEWIRE else {'PULSE_SERVER': '/nonexistent', 'PIPEWIRE_REMOTE': '/nonexistent'})))
        wait(lambda: '"pairing_only"' in self.text(), 'receiver')
        self.controller = Controller(GRANTOR)
        self.api, self.incarnation = self.controller.api, self.controller.incarnation
        # Waits for another receiver of this user, as §2 of resource-handoff.md wants.
        wait(lambda: self.controller.state() == 'idle', 'audio baseline', 20)

    def text(self):
        return (self.folder / 'log').read_text()

    def records(self, name):
        found = []
        for line in self.text().splitlines():
            with contextlib.suppress(ValueError):
                record = json.loads(line)
                if record.get('event') == name:
                    found.append(record)
        return found

    def phone(self):
        self.phones.append(Phone(self.listener))
        return self.phones[-1]

    def begin(self):
        grant = self.controller.grant()
        self.controller.start()
        phone = self.phone()
        session = self.controller.session()
        return grant, session, phone, self.controller.open(grant, session)

    def worker(self):
        with open(f'/proc/{self.process.pid}/task/{self.process.pid}/children') as children:
            return int(wait(lambda: children.seek(0) or children.read().split(), 'worker')[0])

    def revoke(self, grant):
        self.api.RevokeResource(self.incarnation, 'audio', grant, u32(5000), 'other_app')

    def taken(self, *grants):
        """Every frame that AA counted, per role."""
        resources = self.api.GetResources()
        totals = [self.controller.totals(grant) for grant in grants]
        return {role: int(resources[f'audio.ungranted.{role}']) +
                sum(int(t[f'{role}.submitted']) + int(t[f'{role}.overflow']) for t in totals)
                for role in ROLES.values()}

    def alive(self, limit=.25):
        begin = time.monotonic()
        self.api.GetResources()
        took = time.monotonic() - begin
        assert took < limit, f'the control bus took {took:.3f} s'

    def goes_on(self, phone, seconds):
        """For that long the phone session, video and the control bus go on, and every credit comes back."""
        before, lost = phone.ask('pings'), phone.ask('counts')['media']['lost']
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            self.alive()
            time.sleep(.05)
        now = phone.ask('pings')
        assert now['answered'] - before['answered'] >= seconds * 5 and now['worst_ms'] < 250, now
        assert now['pictures'] - before['pictures'] >= seconds * 10, (before, now)
        assert phone.ask('counts')['media']['lost'] == lost, 'a credit was held back'


def gone(pid):
    try:
        return Path(f'/proc/{pid}/stat').read_text().rpartition(')')[2].split()[0] in 'ZX'
    except (FileNotFoundError, ProcessLookupError):  # it can end at any time, also between open and read
        return True


@contextlib.contextmanager
def bench():
    if Path('/etc/android-auto-receiver').exists():
        sys.exit(77)  # the bench programs want its lock
    with tempfile.TemporaryDirectory() as folder:
        running = Bench(Path(folder))
        try:
            yield running
            # Nothing that plays was ever opened. No credit came back twice, or for an older stream.
            for event in ('audio_sink_selected', 'audio_sink_failure'):
                assert not running.records(event), event
            assert not [e for phone in running.phones for e in phone.events if e['event'] == 'wrong_credit']
        except BaseException:
            print(running.text()[-6000:], file=sys.stderr)
            raise
        finally:
            running.process.kill()
            running.process.wait()


def whole_life():
    with bench() as run:
        controller = run.controller
        grant, session, phone, audiod = run.begin()
        controller.signal('AudioStateChanged', lambda s: s[4:] == ('flowing', 'attached'))
        wait(lambda: audiod.ends(2) and len(audiod.ends(3)) >= 2, 'prompts', 12)
        for role, hertz in {1: 500, 2: 1000, 3: 2000}.items():
            assert abs(audiod.tone(role) - hertz) < hertz / 50, (role, audiod.tone(role))

        if PIPEWIRE:
            clients = subprocess.run(['pactl', 'list', 'clients'], check=True, capture_output=True, text=True).stdout
            assert '"pactl"' in clients and '= "aa' not in clients, clients

        # The worker has no descriptor of audiod's socket.
        def sockets(pid):
            found = set()
            for entry in Path(f'/proc/{pid}/fd').iterdir():
                with contextlib.suppress(FileNotFoundError):  # closed since
                    found.add(os.readlink(entry))
            return {link for link in found if link.startswith('socket:')}
        # `ss` names both inodes of a pair in one line.
        mine = str(os.fstat(audiod.socket.fileno()).st_ino)
        lines = subprocess.run(['ss', '-xH'], check=True, capture_output=True, text=True).stdout.splitlines()
        pair = {word for line in lines if mine in line.split() for word in line.split() if word.isdigit()}
        ends = {f'socket:[{inode}]' for inode in pair}
        assert len(ends & sockets(run.process.pid)) == 1 and not ends & sockets(run.worker()), ends

        # Focus: each request is answered once, and the answer is the controller's.
        for command, kind in (('gain', 1), ('transient', 2), ('duck', 3)):
            phone.tell(f'focus {command}')
            request = controller.signal('AudioFocusRequested', lambda s: s[5] == kind)
            controller.api.ReplyAudioFocus(run.incarnation, controller.registration, u64(session), grant, request[4], u32(1))
            assert phone.event('audio_focus') == {'event': 'audio_focus', 'state': 1, 'unsolicited': False}
        controller.api.SetAudioFocus(run.incarnation, grant, u64(session), u32(3))
        assert phone.event('audio_focus') == {'event': 'audio_focus', 'state': 3, 'unsolicited': True}
        wait(lambda: audiod.ends(1) == [1], 'pause')
        controller.api.SetAudioFocus(run.incarnation, grant, u64(session), u32(1))
        phone.event('audio_focus')
        phone.tell('play')
        wait(lambda: any(s['role'] == 1 and not s['end'] for s in audiod.streams.values()), 'music again')

        # A revoke tells the phone first and keeps its session.
        run.revoke(grant)
        assert phone.event('audio_focus') == {'event': 'audio_focus', 'state': 5, 'unsolicited': True}
        audiod.finish()
        controller.confirm(grant, session)
        wait(lambda: controller.totals(grant)['state'] == 'released', 'release')
        settled(controller.totals(grant))
        phone.tell('prompt system')
        wait(lambda: int(run.api.GetResources()['audio.ungranted.system']) > 0, 'ungranted sound')
        second = controller.grant()
        audiod = controller.open(second, session)
        controller.api.SetAudioFocus(run.incarnation, second, u64(session), u32(1))
        wait(lambda: len(audiod.samples[1]) > 48000, 'sound of the second grant')
        assert phone.quiet() == run.taken(grant, second)

        # A delivery over the limit is the phone's fault: its session ends, with END 3.
        phone.tell('oversize')
        audiod.finish()
        assert audiod.ends(1)[-1] in (1, 3)
        wait(lambda: any(e.get('detail') == 'audio_delivery' for e in run.records('err')), 'refusal')
        controller.confirm(second, session)

        # Its next session, and the one after the cable was unplugged, play under the same grant.
        for how in ('unplug', 'sleep'):
            controller.start()
            phone = run.phone()
            session = wait(lambda: controller.session() > session and controller.session(), 'next session')
            wait(lambda: controller.state() == 'granted', 'the grant back')
            audiod = controller.open(second, session)
            wait(lambda: len(audiod.samples[1]) > 24000, 'sound again', 10)
            if how == 'unplug':
                phone.tell('unplug')
            else:
                run.api.ReleaseAll(run.incarnation, u32(5000), 'sleep')
            audiod.finish()
            controller.confirm(second, session)
        wait(lambda: controller.totals(second)['state'] == 'released', 'release')
        settled(controller.totals(second))


def worker_dies():
    """At every step. What it handed over is counted, and the grant serves the next worker."""
    with bench() as run:
        controller = run.controller
        grant = controller.grant()
        before = dict.fromkeys(ROLES.values(), 0)
        for step in ('waiting for OpenAudio', 'before ATTACH', 'playing', 'audiod stalled', 'handed over', 'focus unsent'):
            controller.start()
            phone = run.phone()
            session = controller.session()
            wait(lambda: controller.state() == 'granted', 'the grant')
            audiod = None
            if step == 'before ATTACH':
                attempt = run.api.OpenAudio(run.incarnation, grant, u64(session), u32(3), u32(4096))[0]
            elif step != 'waiting for OpenAudio':
                audiod = controller.open(grant, session)
                wait(lambda: len(audiod.samples[1]) > 24000, f'sound ({step})')
            worker = run.worker()
            if step == 'audiod stalled':
                audiod.stalled = True
                # More than the socket takes, so the rest waits in AA. Less than the grant's capacity.
                wait(lambda: int(controller.totals(grant)['media.held']) > 48000, 'unsent sound')
                cancelled = int(controller.totals(grant)['media.aa_cancel'])
            exact = step == 'handed over'
            if exact:
                phone.quiet(200)
                os.kill(run.process.pid, signal.SIGSTOP)
                time.sleep(.5)  # all of it waits in the relay
                sent = phone.quiet()
                already = before
            if step == 'focus unsent':
                os.kill(worker, signal.SIGSTOP)
                run.revoke(grant)
                audiod.finish()
                controller.confirm(grant, session)
                time.sleep(.2)
                assert controller.state() == 'revoking', 'the phone was never told'
            time.sleep(.1)
            os.kill(worker, signal.SIGKILL)
            if exact:
                time.sleep(.1)
                os.kill(run.process.pid, signal.SIGCONT)
            if step == 'before ATTACH':
                os.close(attempt.take())
            wait(lambda: int(run.api.GetResources()['audio.session']) != session, f'the end ({step})')
            if audiod:
                audiod.stalled = False
                audiod.finish()
                if step == 'audiod stalled':
                    assert int(controller.totals(grant)['media.aa_cancel']) > cancelled
                if step != 'focus unsent':
                    # A full socket has no room for the END. EOF says the same.
                    end = [s['end'] for s in audiod.streams.values() if s['role'] == 1][-1]
                    assert end == 3 or end == 0 and step != 'playing', (step, end)
                    controller.confirm(grant, session)
            if exact:
                taken = run.taken(grant)
                assert {role: taken[role] - already[role] for role in taken} == sent, (taken, already, sent)
            before = run.taken(grant)
            settled(controller.totals(grant))
            run.alive()
        wait(lambda: controller.totals(grant)['state'] == 'released', 'release')


def audiod_stalls():
    with bench() as run:
        controller = run.controller
        grant, session, phone, audiod = run.begin()
        wait(lambda: len(audiod.samples[1]) > 24000, 'sound')
        for seconds in (.3, 1.2, 10):
            audiod.stalled = True
            run.goes_on(phone, seconds)
            totals = controller.totals(grant)
            audiod.stalled = False
            # The grant's capacity of 2 s covers the short ones.
            overflow = int(totals['media.overflow'])
            assert overflow > 48000 * 6 if seconds > 2 else overflow == 0, totals
            assert int(totals['media.held']) <= 96000
            heard = len(audiod.samples[1])
            wait(lambda: len(audiod.samples[1]) > heard + 144000, 'sound after the stall')
        assert audiod.ends(1) == [6], audiod.ends(1)
        assert phone.quiet() == run.taken(grant)


def audiod_dies():
    with bench() as run:
        controller = run.controller
        grant, session, phone, audiod = run.begin()
        wait(lambda: len(audiod.samples[1]) > 24000, 'sound')
        audiod.kill()
        controller.signal('AudioStateChanged', lambda s: s[4:] == ('eof', 'eof'))
        run.goes_on(phone, 10)
        assert int(controller.totals(grant)['media.overflow']) > 48000 * 6
        run.revoke(grant)
        assert phone.event('audio_focus')['state'] == 5
        controller.confirm(grant, session)
        wait(lambda: controller.totals(grant)['state'] == 'released', 'release')
        settled(controller.totals(grant))
        # The next grant and a gain are enough.
        second = controller.grant()
        audiod = controller.open(second, session)
        controller.api.SetAudioFocus(run.incarnation, second, u64(session), u32(1))
        wait(lambda: len(audiod.samples[1]) > 48000, 'sound again')
        assert phone.quiet() == run.taken(grant, second)


def audiod_never_comes():
    with bench() as run:
        controller = run.controller
        grant = controller.grant()
        controller.start()
        phone = run.phone()
        session = controller.session()
        run.goes_on(phone, 10)
        assert int(controller.totals(grant)['media.overflow']) > 48000 * 6
        audiod = controller.open(grant, session)
        wait(lambda: len(audiod.samples[1]) > 96000 + 48000, 'sound in the end')
        assert audiod.ends(1) == [6], audiod.ends(1)
        assert phone.quiet() == run.taken(grant)


def supervisor_stops():
    """For 1 s: the worker goes on alone and nothing is lost. For good: that costs the session, and
    its death the worker."""
    with bench() as run:
        controller = run.controller
        grant, session, phone, audiod = run.begin()
        wait(lambda: len(audiod.samples[1]) > 24000, 'sound')
        before, lost = phone.ask('pings'), phone.ask('counts')['media']['lost']
        os.kill(run.process.pid, signal.SIGSTOP)
        time.sleep(1)
        now, counts = phone.ask('pings'), phone.ask('counts')
        os.kill(run.process.pid, signal.SIGCONT)
        assert now['answered'] - before['answered'] >= 5 and now['worst_ms'] < 250, now
        assert now['pictures'] - before['pictures'] >= 10, (before, now)
        assert counts['media']['lost'] == lost, 'a credit was held back'
        heard = len(audiod.samples[1])
        wait(lambda: len(audiod.samples[1]) > heard + 72000, 'sound after it')
        assert phone.quiet(1000) == run.taken(grant)
        assert controller.session() == session and int(controller.totals(grant)['media.overflow']) == 0

        # Beyond what the relay keeps, the worker ends the session itself.
        worker = run.worker()
        audiod.stalled = True  # nobody reads its reports
        os.kill(run.process.pid, signal.SIGSTOP)
        begin = time.monotonic()
        wait(lambda: gone(worker), 'end of the worker', 12)
        print(f'the worker waited {time.monotonic() - begin:.1f} s for its supervisor')
        os.kill(run.process.pid, signal.SIGCONT)
        audiod.stalled = False
        audiod.finish()
        controller.confirm(grant, session)
        settled(controller.totals(grant))
        wait(lambda: controller.state() == 'granted', 'the grant back')
        wait(lambda: int(run.api.GetResources()['audio.session']) == 0, 'the end')
        controller.start()
        run.phone()
        audiod = controller.open(grant, controller.session())
        wait(lambda: len(audiod.samples[1]) > 24000, 'sound of the next session')

        worker = run.worker()
        run.process.kill()
        run.process.wait()
        audiod.thread.join(1)
        assert not audiod.thread.is_alive() and not audiod.error
        assert 3 not in audiod.ends(1)  # a bare EOF
        wait(lambda: gone(worker), 'end of the worker', 2)


def timing():
    """Prints how long a location withdrawal takes while sound plays."""
    with bench() as run:
        run.api.SetLocationProvider(True)
        grant, session, phone, audiod = run.begin()
        wait(lambda: len(audiod.samples[1]) > 24000, 'sound')
        took = []
        end = time.monotonic() + 12
        while time.monotonic() < end:
            run.api.SetLocationProvider(True)
            for _ in range(3):
                run.api.PushLocation({'latitude_e7': '1', 'longitude_e7': '1', 'accuracy_mm': '5000',
                                      'monotonic_ms': str(time.clock_gettime_ns(time.CLOCK_BOOTTIME) // 1_000_000)})
                run.api.GetResources()
                time.sleep(.03)
            begin = time.monotonic_ns()
            run.api.SetLocationProvider(False)
            took.append((time.monotonic_ns() - begin) / 1e6)
        run.api.ReleaseAll(run.incarnation, u32(5000), 'sleep')
        audiod.finish()
        assert run.records('location_first_batch')  # the phone did get fixes
        took.sort()
        print(f'location withdrawals {len(took)}: median {took[len(took) // 2]:.2f} ms, '
              f'p99 {took[len(took) * 99 // 100]:.2f} ms, worst {took[-1]:.2f} ms')
        assert took[len(took) * 99 // 100] < 60, took


{'life': whole_life, 'kill': worker_dies, 'stall': audiod_stalls, 'dead': audiod_dies, 'absent': audiod_never_comes,
 'stuck': supervisor_stops, 'timing': timing}[PART]()
