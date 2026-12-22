"""Synthetic Linux owner integration with private fake radio/session/media peers.

No Bluetooth, Wi-Fi, USB, native authentication library or identity file is used.
The real Rust owner handles TCP lifetime, fd transfer, timers and worker cleanup.
"""
import array
import hashlib
import json
import os
from pathlib import Path
import queue
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests/reference'))
from nearby_wire import pack_frame as nearby_frame


def exact(sock, count):
    data = bytearray()
    while len(data) < count:
        part = sock.recv(count - len(data))
        if not part:
            raise EOFError()
        data.extend(part)
    return bytes(data)


def free_ports():
    for _ in range(100):
        first = socket.socket()
        first.bind(('127.0.0.1', 0))
        port = first.getsockname()[1]
        sockets = [first]
        try:
            for offset in (1, 2):
                endpoint = socket.socket()
                sockets.append(endpoint)
                endpoint.bind(('127.0.0.1', port + offset))
            return port
        except OSError:
            pass
        finally:
            for endpoint in sockets:
                endpoint.close()
    raise AssertionError('no three adjacent loopback ports')


class MediaState:
    """Per-projection mock media endpoint state.

    The backend consumes one mock media descriptor per begin_media(), so a
    reconnect scenario passes media_count > 1 and gets one state object per
    projection in FIFO order (the old single descriptor could only ever show a
    first projection, never a real re-projection)."""

    def __init__(self):
        self.video = threading.Event()
        self.ended = threading.Event()
        # Lock screen / temporary stream stall: frames stop, the projection does not end.
        self.stalled = threading.Event()
        self.return_projection = 0


class Harness:
    address = '02:00:00:00:00:01'
    peer = '02:00:00:00:00:02'

    def __init__(self, binary, base=None, pair_seconds=None, fail_ports=False, stall_prepare=False, managed_handoff=False, fail_auth=False, reconnect_peer=None, identity_dir=None, media_count=1):
        self.binary = str(Path(binary).resolve())
        self._tmpdir = None if identity_dir is not None else tempfile.TemporaryDirectory(prefix="hellocar-backend-test-")
        self.identity_dir = Path(identity_dir) if identity_dir is not None else Path(self._tmpdir.name)
        self.identity_path = self.identity_dir / "identity.json"
        self.last_peer_path = self.identity_dir / "last_peer"
        self.base = free_ports() if base is None else base
        self.pair_seconds = pair_seconds
        self.fail_ports = fail_ports
        self.stall_prepare = stall_prepare
        self.managed_handoff=managed_handoff
        self.radio_handoff=False
        self.fail_auth=fail_auth
        self.sight_connection = None
        self.control_open = False
        self.sight = socket.socket()
        self.sight.bind(('127.0.0.1', 0))
        self.sight.listen()
        self.sight.settimeout(15)
        self.sight_port = self.sight.getsockname()[1]
        self.trace = []
        # (monotonic time, 'radio' | 'session' | 'media', operation) for real-time assertions.
        self.stamped = []
        self.audio_commands = []
        self.events = []
        # (monotonic arrival time, event name, value) for real-time assertions.
        self.event_stamps = []
        # (monotonic send time, IPC message) for exact private-radio ordering.
        self.radio_sends = []
        self.errors = queue.Queue()
        self.stopping = threading.Event()
        self.radio_lock = threading.Lock()
        self.adv_paused = False
        self.adv_pause_fails = False
        self.adv_resume_fails = False
        # Ambiguous pause: the radio is actually closed, but its IPC reply says
        # pause_unknown / not paused, as can happen after a BlueZ timeout.
        self.adv_pause_timeout_closed = False
        self.end_projection_on_pause_timeout = False
        # An unexpected Release is delivered before each failed resume reply.
        self.adv_resume_release_then_fail = False
        self.radio_replies = []
        # Radio-response shaping for timeout / late-success and main-loop stall tests.
        self.adv_pause_delay = 0.0
        self.adv_resume_delay = 0.0
        self.adv_pause_late_ok = False
        self.adv_resume_late_ok = False
        self.adv_method = 'bluez'
        self.adv_state = 'on'
        self.threads = []
        self.sockets = []
        radio, child_radio = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        session, child_session = socket.socketpair()
        media_pairs = []
        for _ in range(media_count):
            media, child_media = socket.socketpair()
            media_pairs.append((media, child_media))
        self.radio = radio
        self.sockets.extend((radio, session) + tuple(m for m, _ in media_pairs))
        self.media_states = [MediaState() for _ in range(media_count)]
        # Index of the latest mock media endpoint that received `init`.
        self._media_index = 0
        fds = [child_radio.fileno(), child_session.fileno()] + [c.fileno() for _, c in media_pairs]
        self.command = [*json.loads(os.environ.get('HELLOCAR_RUST_RUNNER', '[]')), self.binary]
        args = [*self.command, 'run', '--test-mode',
                '--test-listen-ip', '127.0.0.1',
                '--test-base-port', str(self.base), '--identity', str(self.identity_path)]
        if managed_handoff:args.append('--managed-handoff')
        args.extend(('--peer', self.peer) if pair_seconds is None else
                    ('--pair', str(pair_seconds)))
        if reconnect_peer:args.extend(('--reconnect-peer',reconnect_peer))
        for name, fd in zip(('radio', 'session'), fds[:2]):
            args.extend((f'--test-{name}-fd', str(fd)))
        # One --test-media-fd per projection: the receiver consumes them in order.
        for fd in fds[2:]:
            args.extend(('--test-media-fd', str(fd)))
        self.process = subprocess.Popen(args, pass_fds=fds, stdout=subprocess.PIPE,
                                        stderr=subprocess.PIPE, text=True)
        for child in [child_radio, child_session] + [c for _, c in media_pairs]:
            child.close()
        self.start(self.radio_worker)
        self.start(lambda: self.rpc_worker(session, self.session))
        for index, (media_endpoint, _) in enumerate(media_pairs):
            self.start(lambda endpoint=media_endpoint, i=index: self.rpc_worker(endpoint, lambda value: self.media(value, i)))
        self.start(self.read_events)
        self.start(self.sight_worker)

    # The current projection's mock media state (the one a test drives with
    # .ended.set(), .return_projection = n, .stalled.set(), ...).
    @property
    def media_state(self):
        return self.media_states[self._media_index]

    @property
    def video(self): return self.media_state.video
    @property
    def ended(self): return self.media_state.ended
    @property
    def stalled(self): return self.media_state.stalled
    @property
    def return_projection(self): return self.media_state.return_projection
    @return_projection.setter
    def return_projection(self, value): self.media_state.return_projection = value

    def start(self, operation):
        def checked():
            try:
                operation()
            except (EOFError, OSError) as error:
                if not self.stopping.is_set():
                    self.errors.put(error)
            except BaseException as error:
                self.errors.put(error)
        thread = threading.Thread(target=checked, daemon=True)
        self.threads.append(thread)
        thread.start()

    def check(self):
        if not self.errors.empty():
            raise self.errors.get()

    def wait(self, predicate, seconds=5):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            self.check()
            if predicate():
                return
            if self.process.poll() is not None:
                raise AssertionError('backend exited: ' + self.process.stderr.read())
            time.sleep(.02)
        raise AssertionError('backend condition timed out; events=' + repr(self.events))

    def event(self, name):
        return [value for value in self.events if value.get('event') == name]

    def read_events(self):
        for line in self.process.stdout:
            value = json.loads(line)
            assert 'key' not in value and 'password' not in value
            self.events.append(value)
            self.event_stamps.append((time.monotonic(), value.get('event'), value))

    def send_radio(self, value, fd=None):
        with self.radio_lock:
            self.radio_sends.append((time.monotonic(), dict(value)))
            ancillary = [] if fd is None else [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                                               array.array('i', [fd]))]
            self.radio.sendmsg([json.dumps(value).encode()], ancillary)

    def delayed_send(self, value):
        # A late reply may race the harness closing once a test has already failed.
        try:
            self.send_radio(value)
        except OSError:
            pass

    def radio_worker(self):
        while True:
            value = json.loads(self.radio.recv(65536))
            operation = value.get('op', 'prepare')
            self.trace.append(('radio', operation))
            self.stamped.append((time.monotonic(), 'radio', operation))
            result = {'id': value['id'], 'ok': True}
            if operation == 'prepare':
                assert value['managed_handoff']==self.managed_handoff
                if self.stall_prepare:
                    continue
                assert value['peer'] == (self.peer if self.pair_seconds is None else None)
                assert value['pair_seconds'] == (self.pair_seconds or 0)
                result.update(ready=True, address=self.address, offer={
                    'ssid': 'HelloCar', 'bssid': self.address, 'password': '12345678',
                    'owner_ip': '127.0.0.1', 'client_ip': '127.0.0.1',
                    'frequency': 5745, 'port': self.base})
            elif operation == 'activate':
                assert ('session', 'init') in self.trace
                # Network listeners must be bound before discoverability begins.
                for offset in range(3):
                    with socket.create_connection(('127.0.0.1', self.base + offset), 1):
                        pass
            elif operation == "advertising-pause":
                if self.adv_pause_delay:
                    time.sleep(self.adv_pause_delay)
                if self.adv_pause_timeout_closed:
                    self.adv_paused = True
                    self.adv_state = 'closed'
                    if self.end_projection_on_pause_timeout:
                        # Mark the genuine stream end before replying so this test
                        # cannot race the owner's 1 s pause retry.
                        self.media_state.ended.set()
                    result.update(event="advertising_pause_failed", reason="advertising_pause_timeout",
                                  advertising_paused=False, advertising_state="pause_unknown")
                elif self.adv_pause_fails:
                    result.update(event="advertising_pause_failed", reason="advertising_pause_rejected", advertising_paused=self.adv_paused)
                else:
                    self.adv_paused = True
                    self.adv_state = 'paused'
                    result.update(event="advertising_paused", method=self.adv_method)
                if self.adv_pause_late_ok:
                    # Finish after the owner's 2 s wait: late reply keeps the id.
                    late = dict(result); late['ok'] = True
                    threading.Timer(2.3, lambda v=late: self.delayed_send(v)).start()
                    continue
            elif operation == "advertising-resume":
                if self.adv_resume_delay:
                    time.sleep(self.adv_resume_delay)
                if self.adv_resume_release_then_fail:
                    self.adv_paused = False
                    self.adv_state = 'off'
                    # Preserve the real worker ordering: unsolicited Release first,
                    # followed by this request's reply using its original id. The real
                    # worker tags the Release with the resume request id it voids.
                    self.send_radio({'event': 'advertising_released_unexpectedly', 'method': self.adv_method,
                                     'resume_request_id': value['id']})
                    result.update(event="advertising_resume_failed", reason="advertising_released",
                                  advertising_paused=False, advertising_state="off")
                elif self.adv_resume_fails:
                    result.update(event="advertising_resume_failed", reason="advertising_resume_rejected", advertising_paused=self.adv_paused)
                else:
                    self.adv_paused = False
                    self.adv_state = 'on'
                    result.update(event="advertising_resumed", method=self.adv_method)
                if self.adv_resume_late_ok:
                    late = dict(result); late['ok'] = True
                    threading.Timer(2.3, lambda v=late: self.delayed_send(v)).start()
                    continue
            elif operation == "status":
                result.update(advertising_paused=self.adv_paused, advertising_method=self.adv_method, advertising_state=self.adv_state)
            if operation=='close':self.radio_handoff=value.get('handoff',False)
            self.radio_replies.append((time.monotonic(), operation, value.get('id'), dict(result)))
            self.send_radio(result)
            if operation == 'close':
                return

    def rpc_worker(self, endpoint, handler):
        while True:
            length, = struct.unpack('!I', exact(endpoint, 4))
            assert 0 < length <= 262144
            value = json.loads(exact(endpoint, length))
            result = dict(handler(value))
            result.setdefault('ok', True)
            data = json.dumps(result).encode()
            endpoint.sendall(struct.pack('!I', len(data)) + data)
            if value.get('op') == 'close':
                return

    def session(self, value):
        operation = value.get('op', 'init')
        self.trace.append(('session', operation))
        self.stamped.append((time.monotonic(), 'session', operation))
        if operation == 'init':
            seed = ('00040A00' + self.address.replace(':', '')).encode()
            own = hashlib.sha256(seed).hexdigest().upper().encode()
            return {'ready': True, 'wire_identity_sha256': hashlib.sha256(own).hexdigest()}
        if operation == 'auth-open':
            return {'generation': 1}
        if operation == 'open':
            return {'channel':7}
        if operation == 'nearby':
            assert value['channel']==7 and bytes.fromhex(value['payload'])==b'NEGOTIATE'
            return {'business_endpoint':18}
        if operation == 'auth':
            assert json.loads(value['envelope']) == {'synthetic': True}
            if self.fail_auth:return {'ok':False,'failure':'auth_failed','error':'private packet PIN=123456'}
            return {'metadata': {'key_ready': True}, 'key': bytes(range(16)).hex()}
        if operation == 'dmsdp-open':
            assert value['generation'] == 1
            assert not self.control_open
            self.control_open = True
            return {'session': 2, 'initial': b'INIT'.hex()}
        if operation == 'dmsdp-ports' and self.fail_ports:
            return {'ok': False, 'error': 'synthetic rejected ports'}
        if operation == 'dmsdp-close':
            assert value['session'] == 2 and self.control_open
            self.control_open = False
        if operation == 'dmsdp-receive':
            data = bytes.fromhex(value['data'])
            if data.startswith(b'$'):
                # Decode native display and audio focus records with the Rust
                # codec before passing its events through the real owner.
                def framed(payload,kind=0):
                    return bytes([kind])+len(payload).to_bytes(2,'big')+payload
                negotiation=framed(b'SET_PARAMETER * DMSDP/1.0\r\nCSeq: 1\r\nCryptoVer: 1\r\nCryptoSwitch: 222\r\nCryptoAlg: null\r\n\r\n')
                request=dict(op='dmsdp-session',key='',device_info=dict(deviceId='synthetic-owner',deviceName='HelloCar'),audio=False,steps=[dict(receive=negotiation.hex()),dict(receive=framed(data).hex())])
                native=subprocess.run([*self.command, 'codec'],input=json.dumps(request)+'\n',text=True,capture_output=True,check=True,timeout=5)
                decoded=json.loads(native.stdout)
                assert decoded['ok'], decoded
                return dict(events=decoded['result']['steps'][1]['events'],pending=[],state=dict(negotiated=True,media_port=self.sight_port))
            audio = {
                b'MIC_READY': dict(microphone_ready=True,service='mic1',port=55300,session=44),
                b'MEDIA_READY': dict(audio_ready=True, service='speaker1', modem=False, port=55100, session=42),
                b'CALL_READY': dict(audio_ready=True, service='modemSpeaker', modem=True, port=55200, session=43),
                b'MEDIA_STOP': dict(audio_stopped=True, service='speaker1', modem=False),
                b'CALL_STOP': dict(audio_stopped=True, service='modemSpeaker', modem=True),
            }
            return {'events': [audio[data]] if data in audio else ([{'valid': True}] if data == b'VALID' else []), 'pending': [],
                    'state': {'negotiated': True, 'media_port': self.sight_port}}
        if operation == 'dmsdp-heartbeat':
            return {'heartbeat': b'H'.hex(), 'pending': []}
        if operation == 'hisight-open':
            return {'session': 3, 'initial': b'ANNOUNCE'.hex()}
        if operation == 'hisight-receive':
            return {'events':[], 'pending': [], 'state': {'media_endpoint': 50100,
                                             'input_endpoint': 50101}}
        if operation == 'hisight-play':
            return {'pending': [b'PLAY'.hex()]}
        if operation == 'hisight-teardown':
            return {'teardown': b'TEARDOWN'.hex()}
        return {'pending': []}

    def media(self, value, index=0):
        state = self.media_states[index]
        operation = value.get('op', 'init')
        if operation == 'init':
            # The receiver consumes mock media descriptors in FIFO order; the newest
            # `init` identifies the projection the test is driving now.
            self._media_index = index
        self.trace.append(('media', operation))
        self.stamped.append((time.monotonic(), 'media', operation))
        if operation == 'init':
            assert value['key'] == bytes(range(16)).hex()
            assert value['audio_binary'] == '/usr/bin/ffmpeg'
            return {'ready': True, 'audio_ports': [50102, -1], 'state': {}}
        if operation == 'set-video':
            state.video.set()
        if operation in ('audio-service', 'audio-role', 'audio-ready', 'audio-stop'):
            self.audio_commands.append(dict(value))
        active = state.video.is_set() and not state.ended.is_set() and not state.stalled.is_set()
        return {'state': {'active': active, 'connected': active, 'return_projection': state.return_projection,
                          'video_ended': state.ended.is_set(), 'video_frames': int(active),
                          'epoch_video_frames': int(active)}}

    def sight_worker(self):
        # One Sight TCP connection per projection: keep accepting so a real
        # re-projection (reconnect scenarios) is served like the first one.
        while not self.stopping.is_set():
            try:
                endpoint, _ = self.sight.accept()
            except OSError:
                return
            self.sockets.append(endpoint)
            self.sight_connection = endpoint
            self.start(lambda ep=endpoint: self.handle_sight(ep))

    def handle_sight(self, endpoint):
        endpoint.settimeout(15)
        assert exact(endpoint, len(b'ANNOUNCE')) == b'ANNOUNCE'
        endpoint.sendall(b'SETUP')
        received = bytearray()
        while True:
            part = endpoint.recv(4096)
            if not part:
                break
            received.extend(part)
        assert b'PLAY' in received and b'TEARDOWN' in received
        self.trace.append(('sight', 'teardown-received'))

    def authenticate(self):
        self.wait(lambda: bool(self.event('ready')))
        auths_before = self.trace.count(('session', 'auth'))
        releases_before = self.trace.count(('radio', 'release'))
        remote, handed = socket.socketpair()
        self.send_radio({'event': 'rfcomm', 'stream': 'business', 'device': '/mock/phone',
                         'address': self.peer}, handed.fileno())
        handed.close()
        remote.sendall(b'{"synthetic":true}')
        self.wait(lambda: self.trace.count(('session', 'auth')) > auths_before)
        remote.close()
        self.wait(lambda: self.trace.count(('radio', 'release')) > releases_before)
        if not getattr(self, '_authenticated_once', False):
            assert ('session', 'auth-close') not in self.trace
            self._authenticated_once = True

    def fail_reconnect(self):
        """The same peer reopens the business channel and authentication fails."""
        auths_before = self.trace.count(('session', 'auth'))
        releases_before = self.trace.count(('radio', 'release'))
        stopped_before = len(self.event('auth_parse_stopped'))
        previous = self.fail_auth
        self.fail_auth = True
        remote = None
        try:
            remote, handed = socket.socketpair()
            self.send_radio({'event': 'rfcomm', 'stream': 'business', 'device': '/mock/phone',
                             'address': self.peer}, handed.fileno())
            handed.close()
            remote.sendall(b'{"synthetic":true}')
            self.wait(lambda: self.trace.count(('session', 'auth')) > auths_before)
            self.wait(lambda: len(self.event('auth_parse_stopped')) > stopped_before)
            remote.close(); remote = None
            self.wait(lambda: self.trace.count(('radio', 'release')) > releases_before)
        finally:
            if remote: remote.close()
            self.fail_auth = previous

    def project(self, wait_active=True):
        endpoint = socket.create_connection(('127.0.0.1', self.base + 2), 2)
        endpoint.settimeout(2)
        self.sockets.append(endpoint)
        assert exact(endpoint, 4) == b'INIT'
        before = sum(1 for value in self.event('bridge_stats') if value.get('active'))
        endpoint.sendall(b'VALID')
        if wait_active:
            self.wait(lambda: sum(1 for value in self.event('bridge_stats') if value.get('active')) > before)
        else:
            self.wait(lambda: ('radio', 'advertising-pause') in self.trace)
        return endpoint

    def close(self):
        # An unused inherited media endpoint closes with its owner at shutdown;
        # EOF is expected from this point, while prior queued failures remain.
        self.stopping.set()
        if self.process.poll() is None:
            self.process.send_signal(signal.SIGTERM)
            try:
                self.process.wait(timeout=6)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
                raise AssertionError('backend did not stop within six seconds')
        for endpoint in self.sockets + [self.sight]:
            endpoint.close()
        for thread in self.threads:
            thread.join(.3)
        if self._tmpdir is not None:
            self._tmpdir.cleanup()


# ---- advertising pause/resume (v16 behaviour, fixed per issue #2) -------------

def pause_requests(h):
    return h.trace.count(('radio', 'advertising-pause'))


def resume_requests(h):
    return h.trace.count(('radio', 'advertising-resume'))


def stamped_times(h, kind, name):
    return [t for t, k, n in h.stamped if k == kind and n == name]


def event_times(h, name):
    return [t for t, n, _ in h.event_stamps if n == name]


def wait_until(h, deadline, seconds=None):
    h.wait(lambda: time.monotonic() >= deadline, seconds=seconds or max(1.0, deadline - time.monotonic() + 1.0))


def test_pause_timeout_closed_before_projection_end(binary):
    # The worker has really closed advertising, even though its failed reply says
    # pause_unknown / advertising_paused=false. Ending before the retry must still
    # arm the full 10 s recovery timer and reopen once; never send Release.
    os.environ['HELLOCAR_ADV_RESUME_DELAY_SECS'] = '10'
    uncertain = Harness(binary)
    uncertain.adv_pause_timeout_closed = True
    uncertain.end_projection_on_pause_timeout = True
    try:
        uncertain.authenticate()
        releases_before = uncertain.trace.count(('radio', 'release'))
        uncertain.project(wait_active=False)
        uncertain.wait(lambda: bool(uncertain.event('advertising_pause_failed')), seconds=5)
        failed = uncertain.event('advertising_pause_failed')[-1]
        assert failed.get('reason') == 'advertising_pause_timeout', failed
        pause_replies = [reply for _, op, _, reply in uncertain.radio_replies if op == 'advertising-pause']
        assert len(pause_replies) == 1, pause_replies
        assert pause_replies[0].get('advertising_state') == 'pause_unknown', pause_replies[0]
        assert pause_replies[0].get('advertising_paused') is False, pause_replies[0]
        assert uncertain.adv_paused and uncertain.adv_state == 'closed', 'mock radio actually closed advertising'
        uncertain.wait(lambda: bool(uncertain.event('hisight_closed')), seconds=5)
        uncertain.wait(lambda: bool(uncertain.event('advertising_resume_scheduled')), seconds=5)
        t_end = event_times(uncertain, 'hisight_closed')[-1]
        t_sched = event_times(uncertain, 'advertising_resume_scheduled')[-1]
        assert t_sched >= t_end
        assert uncertain.event('advertising_resume_scheduled')[-1].get('delay') == 10
        assert pause_requests(uncertain) == 1, f'ended before a retry: {pause_requests(uncertain)} pause requests'
        assert uncertain.trace.count(('radio', 'release')) == releases_before, 'no Release after the ambiguous pause'
        uncertain.wait(lambda: bool(uncertain.event('advertising_resumed')), seconds=12)
        t_resume = event_times(uncertain, 'advertising_resumed')[-1]
        assert 9.7 <= t_resume - t_sched <= 11.5, f'reopened {t_resume - t_sched:.3f} s after projection end'
        wait_until(uncertain, t_sched + 13.25, 5)
        assert time.monotonic() - t_sched >= 13.25
        assert resume_requests(uncertain) == 1 and len(uncertain.event('advertising_resumed')) == 1
        assert not uncertain.adv_paused and uncertain.adv_state == 'on'
        assert pause_requests(uncertain) == 1 and uncertain.trace.count(('radio', 'release')) == releases_before
        assert uncertain.process.poll() is None, 'recovery must keep the backend alive'
    finally:
        uncertain.close()
        os.environ.pop('HELLOCAR_ADV_RESUME_DELAY_SECS', None)
    uncertain.check()


def test_resume_release_failure_is_bounded_and_resets_on_new_projection(binary):
    # Every resume first loses advertising unexpectedly, then the same request id
    # receives an advertising_released/off failure. One recovery cycle is bounded
    # at three; a later real projection end gets a fresh three-attempt budget.
    os.environ['HELLOCAR_ADV_RESUME_DELAY_SECS'] = '1'
    retry = Harness(binary, media_count=2)
    retry.adv_resume_release_then_fail = True
    try:
        retry.authenticate()
        retry.project()
        retry.wait(lambda: bool(retry.event('advertising_paused')), seconds=5)
        retry.ended.set()
        retry.wait(lambda: len(retry.event('advertising_resume_abandoned')) == 1, seconds=20)
        assert retry.process.poll() is None and not retry.event('advertising_resumed')
        assert resume_requests(retry) == 3, f'first cycle must stop at three requests, got {resume_requests(retry)}'
        assert len(retry.event('advertising_resume_failed')) == 3
        # The third Release arrives after the third failure has already been counted
        # and abandoned; the owner reports it as already counted and does not re-arm.
        retry.wait(lambda: len(retry.event('advertising_released_unexpectedly')) == 3, seconds=3)
        first_replies = [(rid, reply) for _, op, rid, reply in retry.radio_replies if op == 'advertising-resume']
        assert len(first_replies) == 3, first_replies
        assert all(rid is not None and reply.get('event') == 'advertising_resume_failed'
                   and reply.get('reason') == 'advertising_released'
                   and reply.get('advertising_paused') is False
                   and reply.get('advertising_state') == 'off' for rid, reply in first_replies), first_replies
        release_times = event_times(retry, 'advertising_released_unexpectedly')
        fail_times = event_times(retry, 'advertising_resume_failed')
        assert len(release_times) == len(fail_times) == 3
        ordered_sends = [(sent_at, value) for sent_at, value in retry.radio_sends
                         if value.get('event') in ('advertising_released_unexpectedly',
                                                   'advertising_resume_failed')]
        assert len(ordered_sends) == 6, ordered_sends
        for index, (release, failed) in enumerate(zip(ordered_sends[::2], ordered_sends[1::2])):
            assert release[1].get('event') == 'advertising_released_unexpectedly'
            assert failed[1].get('event') == 'advertising_resume_failed'
            assert failed[1].get('id') == first_replies[index][0], (failed, first_replies[index])
            assert release[0] < failed[0], f'worker sent response before Release: {release} / {failed}'
        assert not retry.adv_paused and retry.adv_state == 'off', 'radio remains physically off after the failed resume'
        first_abandoned = event_times(retry, 'advertising_resume_abandoned')[-1]
        wait_until(retry, first_abandoned + 1.2, 3)
        assert resume_requests(retry) == 3, 'no fourth request after first abandonment'

        # An actual new projection (not another release) clears the per-cycle cap.
        retry.authenticate()
        retry.project()
        retry.wait(lambda: retry.media_state is retry.media_states[1] and
                   retry.event('bridge_stats')[-1].get('active') is True, seconds=5)
        retry.ended.set()
        retry.wait(lambda: len(retry.event('advertising_resume_abandoned')) == 2, seconds=20)
        assert len(retry.event('advertising_resume_scheduled')) == 2
        assert resume_requests(retry) == 6, f'new projection end must get three fresh attempts, got {resume_requests(retry)}'
        assert len(retry.event('advertising_resume_failed')) == 6
        retry.wait(lambda: len(retry.event('advertising_released_unexpectedly')) == 6, seconds=3)
        assert retry.process.poll() is None and not retry.event('advertising_resumed')
        second_abandoned = event_times(retry, 'advertising_resume_abandoned')[-1]
        wait_until(retry, second_abandoned + 1.2, 3)
        assert resume_requests(retry) == 6, 'no seventh request after the fresh cycle is abandoned'
    finally:
        retry.close()
        os.environ.pop('HELLOCAR_ADV_RESUME_DELAY_SECS', None)
    retry.check()


def test_pause_switch_off_recovers_release_during_projection(binary):
    # With pause disabled, a BlueZ Release while projecting still needs a 1 s
    # reopen; the projection stays alive. The enabled-switch behavior remains
    # covered by the existing proj_release test below.
    os.environ['HELLOCAR_PAUSE_ADV_ON_PROJECTION'] = '0'
    os.environ['HELLOCAR_ADV_RESUME_DELAY_SECS'] = '1'
    off_active_release = Harness(binary)
    try:
        off_active_release.authenticate()
        off_active_release.project()
        off_active_release.wait(lambda: any(v.get('active') for v in off_active_release.event('bridge_stats')), seconds=5)
        assert pause_requests(off_active_release) == 0 and not off_active_release.event('advertising_paused')
        t_release = time.monotonic()
        off_active_release.adv_paused = True
        off_active_release.adv_state = 'off'
        off_active_release.send_radio({'event': 'advertising_released_unexpectedly', 'method': 'bluez'})
        off_active_release.wait(lambda: bool(off_active_release.event('advertising_released_unexpectedly')), seconds=3)
        off_active_release.wait(lambda: bool(off_active_release.event('advertising_resumed')), seconds=5)
        t_resume = event_times(off_active_release, 'advertising_resumed')[-1]
        assert 0.8 <= t_resume - t_release <= 3.0, f'opened {t_resume - t_release:.3f} s after unexpected Release'
        assert off_active_release.event('advertising_resume_scheduled')[-1].get('delay') == 1
        assert resume_requests(off_active_release) == 1
        assert not off_active_release.adv_paused and off_active_release.adv_state == 'on'
        assert not off_active_release.event('hisight_closed')
        assert off_active_release.event('bridge_stats')[-1].get('active') is True
        assert off_active_release.process.poll() is None
    finally:
        off_active_release.close()
        os.environ.pop('HELLOCAR_PAUSE_ADV_ON_PROJECTION', None)
        os.environ.pop('HELLOCAR_ADV_RESUME_DELAY_SECS', None)
    off_active_release.check()


def run_advertising_tests(binary):
    # 1. Normal flow with the real 10 s countdown: authentication alone never
    #    pauses; a running projection pauses once; the projection end arms one
    #    10 s timer; after the resume the idle broadcast stays on (P0-1).
    normal = Harness(binary)
    try:
        normal.wait(lambda: bool(normal.event('ready')))
        normal.authenticate()
        time.sleep(0.35)  # real elapsed time: still advertising
        assert not normal.adv_paused, 'authenticating must not pause the broadcast'
        assert not normal.event('advertising_paused'), 'no pause before a projection'
        assert pause_requests(normal) == 0 and not normal.event('advertising_pause_requested')
        assert not normal.event('advertising_resume_scheduled')
        normal.project()
        normal.wait(lambda: bool(normal.event('advertising_paused')), seconds=6)
        stages = [e.get('stage') for e in normal.events if e.get('event') == 'stage']
        assert stages.index('session_established') < stages.index('media_received')
        assert normal.adv_paused and pause_requests(normal) == 1
        assert not normal.event('advertising_resume_scheduled'), 'no timer while projecting'
        assert not normal.event('advertising_resumed'), 'no resume while projecting'
        assert normal.process.poll() is None
        time.sleep(0.3)
        normal.ended.set()
        normal.wait(lambda: len(event_times(normal, 'advertising_resume_scheduled')) == 1, seconds=8)
        t_sched = event_times(normal, 'advertising_resume_scheduled')[0]
        assert normal.event('advertising_resume_scheduled')[-1]['delay'] == 10
        # well inside the countdown: still paused, nothing resumed yet
        wait_until(normal, t_sched + 5.0, 7)
        assert normal.adv_paused and not normal.event('advertising_resumed') and resume_requests(normal) == 0
        wait_until(normal, t_sched + 9.0, 5)
        assert normal.adv_paused and not normal.event('advertising_resumed') and resume_requests(normal) == 0
        normal.wait(lambda: bool(normal.event('advertising_resumed')), seconds=4)
        t_resume = event_times(normal, 'advertising_resumed')[0]
        assert 9.7 <= t_resume - t_sched <= 11.5, f'resumed {t_resume - t_sched:.3f} s after the countdown started'
        assert normal.event('advertising_resumed')[-1]['method'] == 'bluez'
        assert not normal.adv_paused and resume_requests(normal) == 1
        # P0-1: after the resume the idle broadcast must stay on (v16 paused again
        # ~10 ms later because the ended projection still counted as qualified).
        wait_until(normal, t_resume + 3.2, 5)
        assert time.monotonic() >= t_sched + 13.0, 'observed at least 13 s after the end'
        assert not normal.adv_paused, 'idle broadcast must stay on after the resume'
        assert pause_requests(normal) == 1, f'a finished projection must not pause again: {pause_requests(normal)} pauses'
        assert len(normal.event('advertising_paused')) == 1
        assert len(normal.event('advertising_pause_requested')) == 1
        assert len(normal.event('advertising_resume_scheduled')) == 1
        assert resume_requests(normal) == 1 and len(normal.event('advertising_resumed')) == 1
        assert normal.process.poll() is None
    finally:
        normal.close()
    normal.check()

    # 2. The feature can be switched off, restoring the old always-advertise behaviour.
    os.environ['HELLOCAR_PAUSE_ADV_ON_PROJECTION'] = '0'
    os.environ['HELLOCAR_ADV_RESUME_DELAY_SECS'] = '1'
    off = Harness(binary)
    try:
        off.authenticate(); off.project()
        off.wait(lambda: any(v.get('active') for v in off.event('bridge_stats')), seconds=5)
        time.sleep(0.3)
        assert not off.event('advertising_pause_requested'), 'the switch must disable pausing'
        assert pause_requests(off) == 0 and not off.adv_paused
        off.ended.set()
        off.wait(lambda: bool(off.event('hisight_closed')), seconds=5)
        time.sleep(0.4)
        assert not off.event('advertising_resume_scheduled') and resume_requests(off) == 0
        # an unexpected BlueZ release still recovers with the pause switch off
        off.adv_paused = True; off.adv_state = 'off'
        off.send_radio({'event': 'advertising_released_unexpectedly', 'method': 'bluez'})
        off.wait(lambda: bool(off.event('advertising_resumed')), seconds=5)
        assert resume_requests(off) == 1 and not off.adv_paused
        assert off.process.poll() is None
    finally:
        off.close()
        os.environ.pop('HELLOCAR_PAUSE_ADV_ON_PROJECTION', None)
        os.environ.pop('HELLOCAR_ADV_RESUME_DELAY_SECS', None)
    off.check()

    # 3. A failing pause is bounded per projection with backoff (P1-1): v16 sent
    #    117 requests in the first second; now at most three attempts (1 s / 2 s
    #    apart), the session keeps running and the log stays bounded.
    bounded = Harness(binary)
    bounded.adv_pause_fails = True
    try:
        bounded.authenticate(); bounded.project()
        bounded.wait(lambda: bool(bounded.event('advertising_pause_failed')), seconds=5)
        first = event_times(bounded, 'advertising_pause_failed')[0]
        wait_until(bounded, first + 0.9, 2)
        assert pause_requests(bounded) == 1, f'bounded retry: {pause_requests(bounded)} requests in the first 0.9 s'
        bounded.wait(lambda: bool(bounded.event('advertising_pause_abandoned')), seconds=10)
        assert pause_requests(bounded) == 3, f'three bounded attempts per projection, got {pause_requests(bounded)}'
        assert len(bounded.event('advertising_pause_failed')) == 3
        assert len(bounded.event('advertising_pause_abandoned')) == 1
        attempts = stamped_times(bounded, 'radio', 'advertising-pause')
        assert attempts[1] - attempts[0] >= 0.85, 'first retry backs off about 1 s'
        assert attempts[2] - attempts[1] >= 1.75, 'second retry backs off about 2 s'
        assert bounded.process.poll() is None and ('radio', 'close') not in bounded.trace
        assert bounded.event('bridge_stats')[-1].get('active') is True, 'the projection keeps running'
        time.sleep(1.2)
        assert pause_requests(bounded) == 3, 'no retry after abandonment'
        # never paused, so a real end has nothing to resume
        bounded.ended.set()
        bounded.wait(lambda: bool(bounded.event('hisight_closed')), seconds=5)
        time.sleep(0.4)
        assert not bounded.event('advertising_resume_scheduled') and resume_requests(bounded) == 0
        assert bounded.process.poll() is None
    finally:
        bounded.close()
    bounded.check()

    # 3b. A pause that failed once is retried after the backoff and can succeed.
    os.environ['HELLOCAR_ADV_RESUME_DELAY_SECS'] = '1'
    recover = Harness(binary)
    recover.adv_pause_fails = True
    try:
        recover.authenticate(); recover.project()
        recover.wait(lambda: bool(recover.event('advertising_pause_failed')), seconds=5)
        recover.adv_pause_fails = False
        recover.wait(lambda: bool(recover.event('advertising_paused')), seconds=5)
        assert recover.adv_paused and pause_requests(recover) == 2
        recover.ended.set()
        recover.wait(lambda: bool(recover.event('advertising_resumed')), seconds=6)
        assert not recover.adv_paused and resume_requests(recover) == 1
    finally:
        recover.close()
        os.environ.pop('HELLOCAR_ADV_RESUME_DELAY_SECS', None)
    recover.check()

    # 4. Reconnect FAILURE at 8 s (P0-2): the same peer reopens the business channel
    #    and authentication fails (epoch 2 -> 3). The failed attempt must not swallow
    #    the original countdown; a second failed attempt must not reset it either.
    lost = Harness(binary)
    try:
        lost.authenticate(); lost.project()
        lost.wait(lambda: bool(lost.event('advertising_paused')), seconds=5)
        lost.ended.set()
        lost.wait(lambda: len(event_times(lost, 'advertising_resume_scheduled')) == 1, seconds=8)
        t_sched = event_times(lost, 'advertising_resume_scheduled')[0]
        epochs_before = {e.get('session_epoch') for e in lost.event('rfcomm_connected')}
        wait_until(lost, t_sched + 8.0, 9)
        lost.fail_reconnect()
        wait_until(lost, t_sched + 8.6, 2)
        lost.fail_reconnect()
        epochs_after = [e.get('session_epoch') for e in lost.event('rfcomm_connected')]
        assert max(epochs_after) > max(epochs_before), 'the reconnect attempt opened a new epoch'
        assert len(lost.event('auth_parse_stopped')) >= 2
        assert len(lost.event('advertising_resume_scheduled')) == 1, 'failed reconnects must not re-arm the countdown'
        assert resume_requests(lost) == 0, 'no resume before the original deadline'
        lost.wait(lambda: bool(lost.event('advertising_resumed')), seconds=5)
        t_resume = event_times(lost, 'advertising_resumed')[0]
        assert 9.7 <= t_resume - t_sched <= 11.5, f'resumed {t_resume - t_sched:.3f} s after the original end'
        assert resume_requests(lost) == 1 and not lost.adv_paused
        wait_until(lost, t_resume + 3.0, 5)
        assert pause_requests(lost) == 1 and len(lost.event('advertising_paused')) == 1, 'no re-pause after the idle resume'
        assert lost.process.poll() is None
    finally:
        lost.close()
    lost.check()

    # 5. Reconnect SUCCESS at 3 s (P0-2): the new qualified projection cancels the
    #    old countdown (without asking for a second pause: already paused); when it
    #    ends at 6 s a fresh 10 s countdown starts and resumes at about 16 s.
    redial = Harness(binary, media_count=2)
    try:
        redial.authenticate(); redial.project()
        redial.wait(lambda: bool(redial.event('advertising_paused')), seconds=5)
        redial.ended.set()
        redial.wait(lambda: len(event_times(redial, 'advertising_resume_scheduled')) == 1, seconds=8)
        t_sched = event_times(redial, 'advertising_resume_scheduled')[0]
        wait_until(redial, t_sched + 3.0, 4)
        redial.authenticate(); redial.project()
        redial.wait(lambda: bool(redial.event('advertising_resume_cancelled')), seconds=3)
        assert redial.media_state is redial.media_states[1], 'the second projection must use a fresh media endpoint'
        assert redial.event('advertising_resume_cancelled')[-1].get('reason') == 'new_projection'
        assert redial.adv_paused and pause_requests(redial) == 1, 'already paused: no duplicate unregister'
        assert len(redial.event('advertising_resume_scheduled')) == 1
        wait_until(redial, t_sched + 6.0, 4)
        assert not redial.event('advertising_resumed') and resume_requests(redial) == 0, 'old countdown was cancelled'
        redial.ended.set()
        redial.wait(lambda: len(event_times(redial, 'advertising_resume_scheduled')) == 2, seconds=8)
        t_sched2 = event_times(redial, 'advertising_resume_scheduled')[1]
        assert 5.7 <= t_sched2 - t_sched <= 7.0, f'second countdown started {t_sched2 - t_sched:.3f} s after the first'
        assert redial.event('advertising_resume_scheduled')[-1]['delay'] == 10
        redial.wait(lambda: bool(redial.event('advertising_resumed')), seconds=12)
        t_resume = event_times(redial, 'advertising_resumed')[0]
        assert 15.5 <= t_resume - t_sched <= 18.0, f'resumed {t_resume - t_sched:.3f} s after the first end'
        assert 9.7 <= t_resume - t_sched2 <= 11.5
        assert resume_requests(redial) == 1 and len(redial.event('advertising_resumed')) == 1
        wait_until(redial, t_resume + 3.0, 5)
        assert not redial.adv_paused and resume_requests(redial) == 1 and pause_requests(redial) == 1
        assert len(redial.event('advertising_paused')) == 1
        assert redial.process.poll() is None
    finally:
        redial.close()
    redial.check()

    # 5b. Reconnect SUCCESS at 8 s (acceptance): the new projection qualifies before
    #     the original 10 s deadline and cancels it; the broadcast stays paused past
    #     that deadline; when this projection ends its own fresh countdown runs.
    redial8 = Harness(binary, media_count=2)
    try:
        redial8.authenticate(); redial8.project()
        redial8.wait(lambda: bool(redial8.event('advertising_paused')), seconds=5)
        redial8.ended.set()
        redial8.wait(lambda: len(event_times(redial8, 'advertising_resume_scheduled')) == 1, seconds=8)
        t_sched = event_times(redial8, 'advertising_resume_scheduled')[0]
        wait_until(redial8, t_sched + 8.0, 9)
        redial8.authenticate(); redial8.project()
        redial8.wait(lambda: bool(redial8.event('advertising_resume_cancelled')), seconds=3)
        assert redial8.media_state is redial8.media_states[1]
        wait_until(redial8, t_sched + 11.3, 4)
        assert not redial8.event('advertising_resumed') and resume_requests(redial8) == 0, \
            'the 8 s reconnect must cancel the original deadline'
        assert pause_requests(redial8) == 1 and redial8.adv_paused, 'still paused during the new projection'
        redial8.ended.set()
        redial8.wait(lambda: len(event_times(redial8, 'advertising_resume_scheduled')) == 2, seconds=8)
        t_end = event_times(redial8, 'advertising_resume_scheduled')[1]
        redial8.wait(lambda: bool(redial8.event('advertising_resumed')), seconds=12)
        t_resume = event_times(redial8, 'advertising_resumed')[0]
        assert 9.7 <= t_resume - t_end <= 11.5, f'resumed {t_resume - t_end:.3f} s after the second end'
        assert 17.0 <= t_resume - t_sched <= 24.0
        assert resume_requests(redial8) == 1 and len(redial8.event('advertising_resumed')) == 1
        assert not redial8.adv_paused and redial8.process.poll() is None
        assert len(redial8.event('advertising_pause_requested')) == 1
    finally:
        redial8.close()
    redial8.check()

    # 6. Return to the car UI, phone lock screen (frames stop), a temporary stream
    #    stall and an ACL disconnect (Wi-Fi takeover) do not end the projection and
    #    must not resume while it is paused; only the real end starts the countdown.
    os.environ['HELLOCAR_ADV_RESUME_DELAY_SECS'] = '1'
    hold = Harness(binary)
    try:
        hold.authenticate(); hold.project()
        hold.wait(lambda: bool(hold.event('advertising_paused')), seconds=5)
        t_hold = time.monotonic()
        before_resume = hold.trace.count(('session', 'dmsdp-display-resume'))
        hold.return_projection += 1
        hold.wait(lambda: hold.trace.count(('session', 'dmsdp-display-resume')) > before_resume, seconds=3)
        hold.stalled.set()  # lock screen / temporary stall: no frames, video_ended stays false
        hold.wait(lambda: any(v.get('active') is False for v in hold.event('bridge_stats')), seconds=4)
        hold.send_radio({'event': 'disconnected', 'device': '/mock/phone'})
        wait_until(hold, t_hold + 2.8, 4)  # almost three resume delays
        assert not hold.event('hisight_closed'), 'temporary states must not end the projection'
        assert not hold.event('advertising_resume_scheduled') and not hold.event('advertising_resumed')
        assert resume_requests(hold) == 0 and hold.adv_paused and hold.process.poll() is None
        hold.stalled.clear()
        hold.wait(lambda: hold.event('bridge_stats')[-1].get('active') is True, seconds=4)
        hold.ended.set()
        hold.wait(lambda: bool(hold.event('advertising_resume_scheduled')), seconds=5)
        hold.wait(lambda: bool(hold.event('advertising_resumed')), seconds=5)
        assert not hold.adv_paused and resume_requests(hold) == 1
    finally:
        hold.close()
        os.environ.pop('HELLOCAR_ADV_RESUME_DELAY_SECS', None)
    hold.check()

    # 7. BlueZ releasing the advertisement unexpectedly (P1-3), unified owner and
    #    worker state: while idle the recovery is scheduled and re-advertises; while
    #    projecting the session keeps running and the countdown waits for the end.
    os.environ['HELLOCAR_ADV_RESUME_DELAY_SECS'] = '1'
    idle = Harness(binary)
    try:
        idle.wait(lambda: bool(idle.event('ready')))
        idle.adv_paused = True; idle.adv_state = 'off'  # worker's new state: broadcast gone
        idle.send_radio({'event': 'advertising_released_unexpectedly', 'method': 'bluez'})
        idle.wait(lambda: bool(idle.event('advertising_released_unexpectedly')), seconds=3)
        idle.wait(lambda: bool(idle.event('advertising_resumed')), seconds=5)
        assert resume_requests(idle) == 1 and not idle.adv_paused
        assert idle.event('advertising_resumed')[-1].get('method') == 'bluez'
        assert idle.process.poll() is None
    finally:
        idle.close()
    idle.check()

    proj_release = Harness(binary)
    try:
        proj_release.authenticate(); proj_release.project()
        proj_release.wait(lambda: bool(proj_release.event('advertising_paused')), seconds=5)
        t_rel = time.monotonic()
        proj_release.adv_paused = True; proj_release.adv_state = 'off'
        proj_release.send_radio({'event': 'advertising_released_unexpectedly', 'method': 'bluez'})
        proj_release.wait(lambda: bool(proj_release.event('advertising_released_unexpectedly')), seconds=3)
        wait_until(proj_release, t_rel + 1.8, 3)
        assert not proj_release.event('advertising_resume_scheduled'), 'release while projecting must not arm the countdown'
        assert resume_requests(proj_release) == 0 and proj_release.process.poll() is None
        assert not proj_release.event('hisight_closed')
        proj_release.ended.set()
        proj_release.wait(lambda: bool(proj_release.event('advertising_resume_scheduled')), seconds=5)
        proj_release.wait(lambda: bool(proj_release.event('advertising_resumed')), seconds=5)
        assert resume_requests(proj_release) == 1 and not proj_release.adv_paused
        assert proj_release.process.poll() is None
    finally:
        proj_release.close()
        os.environ.pop('HELLOCAR_ADV_RESUME_DELAY_SECS', None)
    proj_release.check()

    # 8. Late success after the owner's 2 s IPC wait expired (P1-4, raw-HCI path can
    #    run several HCI commands serially): the late reply reconciles the state and
    #    cancels the scheduled retry instead of leaving the broadcast "paused".
    os.environ['HELLOCAR_ADV_RESUME_DELAY_SECS'] = '1'
    late = Harness(binary)
    late.adv_resume_late_ok = True
    try:
        late.wait(lambda: bool(late.event('ready')))
        late.adv_paused = True; late.adv_state = 'off'
        late.send_radio({'event': 'advertising_released_unexpectedly', 'method': 'raw_hci'})
        late.wait(lambda: bool(late.event('advertising_released_unexpectedly')), seconds=3)
        late.wait(lambda: bool(late.event('advertising_resume_failed')), seconds=6)
        assert resume_requests(late) == 1
        assert not late.event('advertising_resumed'), 'the owner must not report success before the late reply'
        failed = late.event('advertising_resume_failed')[-1]
        assert failed.get('reason') == 'radio_timeout', failed
        late.wait(lambda: bool(late.event('advertising_resumed')), seconds=4)
        resumed = late.event('advertising_resumed')[-1]
        assert resumed.get('late') is True, resumed
        assert not late.adv_paused
        wait_until(late, event_times(late, 'advertising_resumed')[0] + 1.2, 3)
        assert resume_requests(late) == 1, 'late success must cancel the scheduled retry'
        assert len(late.event('advertising_resume_failed')) == 1
        assert late.process.poll() is None
    finally:
        late.close()
        os.environ.pop('HELLOCAR_ADV_RESUME_DELAY_SECS', None)
    late.check()

    # 9. Shutdown while the countdown is armed (P1-5): cancel it and never arm,
    #    resume or log a second countdown during teardown.
    bye = Harness(binary)
    try:
        bye.authenticate(); bye.project()
        bye.wait(lambda: bool(bye.event('advertising_paused')), seconds=5)
        bye.ended.set()
        bye.wait(lambda: len(event_times(bye, 'advertising_resume_scheduled')) == 1, seconds=8)
        time.sleep(0.3)
        bye.process.send_signal(signal.SIGTERM)
        assert bye.process.wait(timeout=6) == 0
        time.sleep(0.1)
        names = [e.get('event') for e in bye.events]
        scheduled = [i for i, n in enumerate(names) if n == 'advertising_resume_scheduled']
        cancelled = [i for i, n in enumerate(names) if n == 'advertising_resume_cancelled']
        assert len(scheduled) == 1, f'shutdown re-armed the countdown: {names[-8:]}'
        assert len(cancelled) == 1 and cancelled[0] > scheduled[0]
        assert bye.event('advertising_resume_cancelled')[-1].get('reason') == 'shutdown'
        assert not bye.event('advertising_resumed') and resume_requests(bye) == 0
    finally:
        bye.close()
    bye.check()

    # 10. A failing resume is bounded (three attempts with backoff), then abandoned.
    os.environ['HELLOCAR_ADV_RESUME_DELAY_SECS'] = '1'
    retry = Harness(binary)
    retry.adv_resume_fails = True
    try:
        retry.authenticate(); retry.project()
        retry.wait(lambda: bool(retry.event('advertising_paused')), seconds=5)
        retry.ended.set()
        retry.wait(lambda: bool(retry.event('advertising_resume_scheduled')), seconds=6)
        retry.wait(lambda: bool(retry.event('advertising_resume_abandoned')), seconds=20)
        assert not retry.event('advertising_resumed'), 'a failing resume must not claim success'
        assert retry.process.poll() is None, 'resume failures must not stop the receiver'
        assert resume_requests(retry) == 3, f'bounded resume attempts, got {resume_requests(retry)}'
        assert retry.adv_paused
        last = event_times(retry, 'advertising_resume_failed')[-1]
        wait_until(retry, last + 1.0, 2)
        assert resume_requests(retry) == 3, 'no attempts after abandonment'
    finally:
        retry.close()
        os.environ.pop('HELLOCAR_ADV_RESUME_DELAY_SECS', None)
    retry.check()

    # 11. 50 consecutive projection cycles (delay 0 for speed): one pause and one
    #     resume per cycle, no duplicate timers, no leaked descriptors or memory.
    os.environ['HELLOCAR_ADV_RESUME_DELAY_SECS'] = '0'
    cycles = 50
    ring = Harness(binary, media_count=cycles)
    try:
        ring.wait(lambda: bool(ring.event('ready')))
        base_fd = base_rss = None
        for cycle in range(1, cycles + 1):
            ring.authenticate()
            ring.project()
            ring.wait(lambda: pause_requests(ring) == cycle, seconds=5)
            assert ring.adv_paused
            ring.ended.set()
            ring.wait(lambda: resume_requests(ring) == cycle, seconds=5)
            ring.wait(lambda: not ring.adv_paused, seconds=3)
            if cycle == 2:
                status = Path(f'/proc/{ring.process.pid}/status').read_text()
                base_rss = int(next(l for l in status.splitlines() if l.startswith('VmRSS')).split()[1])
                base_fd = len(os.listdir(f'/proc/{ring.process.pid}/fd'))
        ring.wait(lambda: len(event_times(ring, 'advertising_resumed')) == cycles, seconds=5)
        time.sleep(0.4)
        status = Path(f'/proc/{ring.process.pid}/status').read_text()
        end_rss = int(next(l for l in status.splitlines() if l.startswith('VmRSS')).split()[1])
        end_fd = len(os.listdir(f'/proc/{ring.process.pid}/fd'))
        assert pause_requests(ring) == cycles and resume_requests(ring) == cycles
        assert len(ring.event('advertising_paused')) == cycles
        assert len(ring.event('advertising_resumed')) == cycles
        assert len(ring.event('advertising_resume_scheduled')) == cycles
        assert not ring.event('advertising_resume_cancelled')
        assert not ring.event('advertising_pause_failed') and not ring.event('advertising_resume_failed')
        assert not ring.event('advertising_pause_abandoned') and not ring.event('advertising_resume_abandoned')
        assert end_fd <= base_fd, f'descriptor leak across {cycles} cycles: {base_fd} -> {end_fd}'
        assert end_rss - base_rss < 8192, f'RSS grew {end_rss - base_rss} kB across {cycles} cycles'
        assert ring.process.poll() is None
    finally:
        ring.close()
        os.environ.pop('HELLOCAR_ADV_RESUME_DELAY_SECS', None)
    ring.check()

    # 12. Main-loop impact of the synchronous pause IPC (P1-1 assessment): a 1.2 s
    #     worker stall delays heartbeats by the same amount but they keep flowing
    #     and the session survives; the worst healthy-worker reply is bounded below
    #     the owner's 2 s wait by the worker-side timeouts.
    stalled = Harness(binary)
    stalled.adv_pause_delay = 1.2
    try:
        stalled.authenticate(); stalled.project()
        stalled.wait(lambda: bool(stalled.event('advertising_paused')), seconds=6)
        req_t = stamped_times(stalled, 'radio', 'advertising-pause')[0]
        reply_t = event_times(stalled, 'advertising_paused')[0]
        stall = reply_t - req_t
        assert 1.1 <= stall <= 1.6, f'pause reply took {stall:.3f} s'
        wait_until(stalled, reply_t + 2.4, 4)
        beats = [t for t, k, n in stalled.stamped if k == 'session' and n == 'dmsdp-heartbeat']
        gaps = [b - a for a, b in zip(beats, beats[1:]) if b > req_t - 1.5]
        assert len(beats) >= 3 and gaps, f'heartbeats around the stall: {beats}'
        biggest = max(gaps)
        assert biggest <= 2.6, f'heartbeat gap {biggest:.3f} s across a {stall:.3f} s blocking call'
        assert stalled.process.poll() is None and not stalled.event('hisight_closed')
        print(f'  [measure] blocking pause call {stall:.3f} s -> largest heartbeat gap {biggest:.3f} s')
    finally:
        stalled.close()
    stalled.check()

    test_pause_timeout_closed_before_projection_end(binary)
    test_resume_release_failure_is_bounded_and_resets_on_new_projection(binary)
    test_pause_switch_off_recovers_release_during_projection(binary)


def run(binary):
    # A newly selected phone must drive the negotiated business-channel request
    # even when an unrelated saved phone supplied the optional reconnect hint.
    pairing=Harness(binary,pair_seconds=120,reconnect_peer='02:00:00:00:00:03')
    remote=None
    try:
        pairing.wait(lambda:bool(pairing.event('ready')))
        remote,handed=socket.socketpair()
        pairing.send_radio({'event':'rfcomm','stream':'control','device':'/mock/new-phone','address':pairing.peer,'initiator':False},handed.fileno())
        handed.close();remote.sendall(nearby_frame(0,b'NEGOTIATE'))
        pairing.wait(lambda:('radio','open-business') in pairing.trace)
        # P0-2: device identifiers are redacted in every emitted log line.
        assert pairing.event('target_selected')[-1]['address']=='xx:xx:xx:xx:xx:xx'
        assert all(pairing.peer not in json.dumps(e) and pairing.peer.replace(':','_') not in json.dumps(e) for e in pairing.events)
    finally:
        if remote:remote.close()
        pairing.close()
    pairing.check()
    rejected=Harness(binary,pair_seconds=120,fail_auth=True)
    remote=None
    try:
        rejected.wait(lambda:bool(rejected.event('ready')))
        remote,handed=socket.socketpair()
        rejected.send_radio({'event':'rfcomm','stream':'business','device':'/mock/new-phone','address':rejected.peer},handed.fileno())
        handed.close();remote.sendall(b'{"synthetic":true}')
        rejected.wait(lambda:bool(rejected.event('auth_parse_stopped')))
        assert rejected.event('auth_parse_stopped')[-1]['reason']=='auth_failed'
        assert '123456' not in json.dumps(rejected.events)
        assert rejected.process.poll() is None
        rejected.wait(lambda:('session','auth-close') in rejected.trace)
    finally:
        if remote:remote.close()
        rejected.close()
    rejected.check()
    # The manager's private signal reaches only an already-ready owner; its
    # radio worker receives explicit handoff intent after graceful teardown.
    for managed,handoff in ((False,False),(True,False),(True,True)):
        selected=Harness(binary,managed_handoff=managed)
        try:
            selected.authenticate();selected.project()
            selected.stopping.set()
            selected.process.send_signal(signal.SIGUSR1 if handoff else signal.SIGTERM)
            assert selected.process.wait(timeout=6)==0
        finally:selected.close()
        selected.check()
        assert selected.radio_handoff==(managed and handoff)
        assert ('session','close') in selected.trace and ('radio','close') in selected.trace

    preparing = Harness(binary, stall_prepare=True)
    try:
        preparing.wait(lambda: ('radio', 'prepare') in preparing.trace)
        assert not preparing.event('ready')
    finally:
        preparing.close()
    preparing.check()
    assert preparing.process.returncode == 0
    assert ('radio', 'close') in preparing.trace

    owner = Harness(binary)
    try:
        owner.authenticate()
        control = owner.project()
        # The actual SDK2 native exit uses module3/cmd103 + BE32 action202
        # + service JSON; a generic RTSP PAUSE must never open our menu.
        owner.sight_connection.sendall(b'PAUSE')
        time.sleep(.08)
        assert ('media','open-menu') not in owner.trace
        body=bytes([103|128])+(202).to_bytes(4,'big')+json.dumps(dict(deviceId='synthetic-owner',deviceName='',serviceId='display1',serviceType=8,properties={},status={}),separators=(',',':')).encode()
        native_exit=b'$'+(3).to_bytes(4,'big')+bytes([255])*4+len(body).to_bytes(2,'big')+body
        control.sendall(native_exit)
        owner.wait(lambda: ('media','open-menu') in owner.trace)
        before_play=owner.trace.count(('session','hisight-play'))
        before_resume=owner.trace.count(('session','dmsdp-display-resume'))
        owner.return_projection=1
        owner.wait(lambda: owner.trace.count(('session','dmsdp-display-resume'))==before_resume+1)
        time.sleep(.35)
        assert owner.trace.count(('session','dmsdp-display-resume'))==before_resume+1
        assert owner.trace.count(('session','hisight-play'))==before_play
        assert not owner.event('hisight_closed') and owner.process.poll() is None
        # Independent speaker lifetimes must reach the media owner with their
        # advertised UDP endpoints, including call takeover and resume cleanup.
        stages = (
            (b'MEDIA_READY', [dict(op='audio-service', service='speaker1', active=True, port=55100), dict(op='audio-ready')]),
            (b'CALL_READY', [dict(op='audio-service', service='modemSpeaker', active=True, port=55200), dict(op='audio-role', role=3), dict(op='audio-ready')]),
            (b'MEDIA_STOP', [dict(op='audio-service', service='speaker1', active=False)]),
            (b'CALL_STOP', [dict(op='audio-service', service='modemSpeaker', active=False), dict(op='audio-role', role=0), dict(op='audio-stop')]),
        )
        def focus(kind,usage=b''):
            return b'$'+(4).to_bytes(4,'big')+kind.to_bytes(4,'big')+len(usage).to_bytes(2,'big')+usage
        stages=stages[:1]+(
            (b'MIC_READY',[]),
            (focus(2,b'2'),[dict(op='audio-role',role=3),dict(op='audio-ready')]),
            (focus(3,b'12'),[]),
            (focus(2,b'13'),[]),
            (focus(2,b'1'),[dict(op='audio-role',role=0),dict(op='audio-ready')]),
            (focus(2,b'2'),[dict(op='audio-role',role=3),dict(op='audio-ready')]),
            (focus(5),[dict(op='audio-role',role=0),dict(op='audio-ready')]),
        )+stages[1:]
        expected_audio = []
        for record, expected in stages:
            expected_audio.extend(expected)
            control.sendall(record)
            owner.wait(lambda: len(owner.audio_commands) >= len(expected_audio))
            if not expected:time.sleep(.05)
            assert owner.audio_commands == expected_audio, 'speaker route/lifetime command mismatch'
        # A second control connection must be rejected without touching the owner.
        with socket.create_connection(('127.0.0.1', owner.base + 2), 2) as duplicate:
            duplicate.settimeout(2)
            assert duplicate.recv(1) == b''
        control.sendall(b'VALID')
        time.sleep(.2)
        assert owner.trace.count(('session', 'dmsdp-open')) == 1
        assert owner.process.poll() is None
        owner.ended.set()
        owner.wait(lambda: bool(owner.event('hisight_closed')))
        assert owner.event('bridge_stats')[-1]['active'] is False
        assert owner.event('bridge_stats')[-1]['epoch_video_frames'] == 0
        owner.wait(lambda: ('sight', 'teardown-received') in owner.trace)
        assert ('session', 'dmsdp-stop-audio') in owner.trace
        assert ('media', 'close') in owner.trace
        assert ('session', 'auth-close') not in owner.trace
    finally:
        owner.close()
    owner.check()
    assert owner.process.returncode == 0
    assert ('session', 'auth-close') in owner.trace
    assert ('session', 'close') in owner.trace and ('radio', 'close') in owner.trace
    assert owner.trace.index(('radio', 'prepare')) < owner.trace.index(('session', 'init')) < owner.trace.index(('radio', 'activate'))

    # The backend closed the accepted control transport first. Its local port
    # remains in TIME_WAIT after the synthetic client closes; bind must still
    # work immediately when the user switches back from the other protocol.
    if sys.platform.startswith('linux'):
        deadline = time.monotonic() + 2
        while True:
            records = Path('/proc/net/tcp').read_text().splitlines()[1:]
            time_wait = any(int(row.split()[1].split(':')[1], 16) == owner.base + 2
                            and row.split()[3] == '06' for row in records)
            if time_wait or time.monotonic() >= deadline:
                break
            time.sleep(.02)
        assert time_wait, 'restart fixture must create a real server-port TIME_WAIT'
    restarted = Harness(binary, base=owner.base, pair_seconds=17)
    try:
        restarted.wait(lambda: bool(restarted.event('ready')))
        restarted.authenticate()
        restarted.wait(lambda: bool(restarted.event('target_selected')))
        assert restarted.event('target_selected')[-1]['address'] == 'xx:xx:xx:xx:xx:xx'
        assert all(restarted.peer not in json.dumps(e) for e in restarted.events)
        assert restarted.process.poll() is None
    finally:
        restarted.close()
    restarted.check()
    assert restarted.process.returncode == 0

    # A private DMSDP token acquired before later initialization fails must be
    # explicitly revoked even though the channel never reached the owned list.
    partial = Harness(binary, fail_ports=True)
    try:
        partial.authenticate()
        with socket.create_connection(('127.0.0.1', partial.base + 2), 2) as control:
            control.settimeout(3)
            assert control.recv(1) == b''
        partial.wait(lambda: ('session', 'dmsdp-close') in partial.trace)
        partial.wait(lambda: ('media', 'close') in partial.trace)
        assert not partial.control_open
        assert partial.trace.index(('session', 'dmsdp-open')) < partial.trace.index(('session', 'dmsdp-ports')) < partial.trace.index(('session', 'dmsdp-close'))
        assert partial.process.poll() is None
    finally:
        partial.close()
    partial.check()
    assert partial.process.returncode == 0

    owner = Harness(binary)
    try:
        owner.authenticate()
        control = owner.project()
        deadline = time.monotonic() + 10
        while not owner.event('control_peer_timeout') and time.monotonic() < deadline:
            try:
                control.sendall(b'x')  # Partial data must not refresh valid-message time.
                control.recv(4096)
            except (OSError, socket.timeout):
                pass
            time.sleep(.2)
        owner.wait(lambda: bool(owner.event('control_peer_timeout')), seconds=2)
        owner.wait(lambda: bool(owner.event('hisight_closed')))
        assert owner.trace.count(('session', 'dmsdp-receive')) >= 4
        assert owner.event('bridge_stats')[-1]['active'] is False
        assert owner.process.poll() is None
    finally:
        owner.close()
    owner.check()
    assert owner.process.returncode == 0
    # v15 review: last_peer is written only after successful HiChain authentication.
    with tempfile.TemporaryDirectory(prefix='hellocar-last-peer-test-') as d:
        ident_dir = Path(d)
        last_peer = ident_dir / 'last_peer'
        # Unauthenticated RFCOMM (business or control/Nearby) must not create the file.
        h = Harness(binary, pair_seconds=120, identity_dir=ident_dir)
        remote = None
        try:
            h.wait(lambda: bool(h.event('ready')))
            remote, handed = socket.socketpair()
            h.send_radio({'event': 'rfcomm', 'stream': 'business', 'device': '/mock/unauth',
                          'address': h.peer}, handed.fileno())
            handed.close()
            time.sleep(.35)
            assert not last_peer.exists(), 'unauthenticated RFCOMM created last_peer'
            assert not h.event('last_peer_saved')
            # Nearby/control rfcomm alone is also not authentication.
            remote.close(); remote = None
            h.wait(lambda: ('radio', 'release') in h.trace)
            remote, handed = socket.socketpair()
            h.send_radio({'event': 'rfcomm', 'stream': 'control', 'device': '/mock/unauth-nearby',
                          'address': h.peer, 'initiator': False}, handed.fileno())
            handed.close()
            time.sleep(.25)
            assert not last_peer.exists(), 'unauthenticated control RFCOMM created last_peer'
        finally:
            if remote: remote.close()
            h.close()
        h.check()
        # Authentication failure must not modify an existing trusted last_peer.
        last_peer.write_text('AA:BB:CC:DD:EE:FF\n')
        os.chmod(last_peer, 0o600)
        h = Harness(binary, pair_seconds=120, fail_auth=True, identity_dir=ident_dir)
        remote = None
        try:
            h.wait(lambda: bool(h.event('ready')))
            remote, handed = socket.socketpair()
            h.send_radio({'event': 'rfcomm', 'stream': 'business', 'device': '/mock/bad-auth',
                          'address': h.peer}, handed.fileno())
            handed.close()
            remote.sendall(b'{"synthetic":true}')
            h.wait(lambda: bool(h.event('auth_parse_stopped')))
            time.sleep(.15)
            assert last_peer.read_text() == 'AA:BB:CC:DD:EE:FF\n', 'failed auth changed last_peer'
            assert (last_peer.stat().st_mode & 0o777) == 0o600
            assert not h.event('last_peer_saved')
        finally:
            if remote: remote.close()
            h.close()
        h.check()
        # Successful authentication writes the accepted peer with mode 0600, no MAC in events.
        last_peer.unlink()
        h = Harness(binary, pair_seconds=120, identity_dir=ident_dir)
        try:
            h.authenticate()
            h.wait(lambda: bool(h.event('last_peer_saved')))
            assert last_peer.read_text() == h.peer.upper() + '\n'
            assert (last_peer.stat().st_mode & 0o777) == 0o600
            assert not (ident_dir / 'last_peer.tmp').exists()
            events = json.dumps(h.events)
            assert h.peer not in events and h.peer.replace(':', '_') not in events
        finally:
            h.close()
        h.check()
    run_advertising_tests(binary)

    print('PASS: Rust backend private workers, auth EOF, duplicate control, media EOF, TIME_WAIT restart, numeric pairing window, partial-init cleanup, valid-message deadline, bounded cleanup, authenticated last_peer and advertising pause/resume')


if __name__ == '__main__':
    if os.name != 'posix':
        raise SystemExit('Linux/Unix private fd integration required')
    run(sys.argv[1])
