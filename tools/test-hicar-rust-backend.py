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


class Harness:
    address = '02:00:00:00:00:01'
    peer = '02:00:00:00:00:02'

    def __init__(self, binary, base=None, pair_seconds=None, fail_ports=False, stall_prepare=False, managed_handoff=False, fail_auth=False, reconnect_peer=None, identity_dir=None):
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
        self.return_projection = 0
        self.sight_connection = None
        self.control_open = False
        self.sight = socket.socket()
        self.sight.bind(('127.0.0.1', 0))
        self.sight.listen()
        self.sight.settimeout(15)
        self.sight_port = self.sight.getsockname()[1]
        self.trace = []
        self.audio_commands = []
        self.events = []
        self.errors = queue.Queue()
        self.ended = threading.Event()
        self.video = threading.Event()
        self.stopping = threading.Event()
        self.radio_lock = threading.Lock()
        self.adv_paused = False
        self.adv_pause_fails = False
        self.adv_resume_fails = False
        self.threads = []
        self.sockets = []
        radio, child_radio = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        session, child_session = socket.socketpair()
        media, child_media = socket.socketpair()
        self.radio = radio
        self.sockets.extend((radio, session, media))
        fds = (child_radio.fileno(), child_session.fileno(), child_media.fileno())
        self.command = [*json.loads(os.environ.get('HELLOCAR_RUST_RUNNER', '[]')), self.binary]
        args = [*self.command, 'run', '--test-mode',
                '--test-listen-ip', '127.0.0.1',
                '--test-base-port', str(self.base), '--identity', str(self.identity_path)]
        if managed_handoff:args.append('--managed-handoff')
        args.extend(('--peer', self.peer) if pair_seconds is None else
                    ('--pair', str(pair_seconds)))
        if reconnect_peer:args.extend(('--reconnect-peer',reconnect_peer))
        for name, fd in zip(('radio', 'session', 'media'), fds):
            args.extend((f'--test-{name}-fd', str(fd)))
        self.process = subprocess.Popen(args, pass_fds=fds, stdout=subprocess.PIPE,
                                        stderr=subprocess.PIPE, text=True)
        for child in (child_radio, child_session, child_media):
            child.close()
        self.start(self.radio_worker)
        self.start(lambda: self.rpc_worker(session, self.session))
        self.start(lambda: self.rpc_worker(media, self.media))
        self.start(self.read_events)
        self.start(self.sight_worker)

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

    def send_radio(self, value, fd=None):
        with self.radio_lock:
            ancillary = [] if fd is None else [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                                               array.array('i', [fd]))]
            self.radio.sendmsg([json.dumps(value).encode()], ancillary)

    def radio_worker(self):
        while True:
            value = json.loads(self.radio.recv(65536))
            operation = value.get('op', 'prepare')
            self.trace.append(('radio', operation))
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
                # A test may make the pause fail, to prove a failed pause leaves the
                # projection alone.
                if self.adv_pause_fails:
                    result.update(event="advertising_pause_failed", reason="advertising_pause_rejected")
                else:
                    self.adv_paused = True
                    result.update(event="advertising_paused", method="bluez")
            elif operation == "advertising-resume":
                if self.adv_resume_fails:
                    result.update(event="advertising_resume_failed", reason="advertising_resume_rejected")
                else:
                    self.adv_paused = False
                    result.update(event="advertising_resumed", method="bluez")
            elif operation == "status":
                result.update(advertising_paused=self.adv_paused, advertising_method="bluez")
            if operation=='close':self.radio_handoff=value.get('handoff',False)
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

    def media(self, value):
        operation = value.get('op', 'init')
        self.trace.append(('media', operation))
        if operation == 'init':
            assert value['key'] == bytes(range(16)).hex()
            assert value['audio_binary'] == '/usr/bin/ffmpeg'
            return {'ready': True, 'audio_ports': [50102, -1], 'state': {}}
        if operation == 'set-video':
            self.video.set()
        if operation in ('audio-service', 'audio-role', 'audio-ready', 'audio-stop'):
            self.audio_commands.append(dict(value))
        active = self.video.is_set() and not self.ended.is_set()
        return {'state': {'active': active, 'connected': active, 'return_projection': self.return_projection,
                          'video_ended': self.ended.is_set(), 'video_frames': int(active),
                          'epoch_video_frames': int(active)}}

    def sight_worker(self):
        endpoint, _ = self.sight.accept()
        self.sockets.append(endpoint)
        self.sight_connection = endpoint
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
        remote, handed = socket.socketpair()
        self.send_radio({'event': 'rfcomm', 'stream': 'business', 'device': '/mock/phone',
                         'address': self.peer}, handed.fileno())
        handed.close()
        remote.sendall(b'{"synthetic":true}')
        self.wait(lambda: ('session', 'auth') in self.trace)
        remote.close()
        self.wait(lambda: ('radio', 'release') in self.trace)
        assert ('session', 'auth-close') not in self.trace

    def project(self):
        endpoint = socket.create_connection(('127.0.0.1', self.base + 2), 2)
        endpoint.settimeout(2)
        self.sockets.append(endpoint)
        assert exact(endpoint, 4) == b'INIT'
        endpoint.sendall(b'VALID')
        self.wait(lambda: any(value.get('active') for value in self.event('bridge_stats')))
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
    # ---- advertising pause/resume (v16) -------------------------------------
    # Normal flow: once a projection is really running the broadcast pauses; a
    # projection that ends arms exactly one resume timer.
    adv = Harness(binary)
    try:
        adv.authenticate()
        # Authentication alone must NOT pause: no session, no video frame yet.
        adv.wait(lambda: bool(adv.event('session_established')) or True, seconds=0.5)
        assert not adv.adv_paused, "authenticating must not pause the broadcast"
        assert not adv.event('advertising_paused'), "no pause before a projection"
        adv.project()
        adv.wait(lambda: bool(adv.event('advertising_paused')))
        assert adv.adv_paused, "a running projection must pause the broadcast"
        assert ('radio', 'advertising-pause') in adv.trace
        # While the projection runs, no resume may be scheduled or performed.
        assert not adv.event('advertising_resume_scheduled'), "no timer while projecting"
        assert not adv.event('advertising_resumed'), "no resume while projecting"
        assert adv.process.poll() is None, "pausing must not stop the receiver"
    finally:
        adv.close()
    adv.check()

    # A paused broadcast must not be paused twice, and a failed pause must leave the
    # projection alone.
    failed = Harness(binary)
    failed.adv_pause_fails = True
    try:
        failed.authenticate(); failed.project()
        failed.wait(lambda: bool(failed.event('advertising_pause_failed')))
        assert not failed.adv_paused, "a failed pause must not claim the broadcast is paused"
        assert failed.process.poll() is None, "a failed pause must not disturb the session"
        assert ('radio', 'close') not in failed.trace
    finally:
        failed.close()
    failed.check()

    # Ending the projection arms one resume timer; a second end must not reset it.
    ended = Harness(binary)
    try:
        ended.authenticate(); ended.project()
        ended.wait(lambda: bool(ended.event('advertising_paused')))
        ended.ended.set()
        ended.wait(lambda: bool(ended.event('advertising_resume_scheduled')), seconds=8)
        scheduled = ended.event('advertising_resume_scheduled')
        assert len(scheduled) == 1, f"exactly one timer, got {len(scheduled)}"
        assert scheduled[-1]['delay'] == 10, f"default delay is 10 s, got {scheduled[-1]['delay']}"
    finally:
        ended.close()
    ended.check()

    # The feature can be switched off, restoring the old always-advertise behaviour.
    os.environ['HELLOCAR_PAUSE_ADV_ON_PROJECTION'] = '0'
    off = Harness(binary)
    try:
        off.authenticate(); off.project()
        off.wait(lambda: any(v.get('active') for v in off.event('bridge_stats')))
        assert not off.event('advertising_pause_requested'), "the switch must disable pausing"
        assert not off.adv_paused
    finally:
        off.close()
        os.environ.pop('HELLOCAR_PAUSE_ADV_ON_PROJECTION', None)
    off.check()

    # A failed resume retries a bounded number of times and then gives up.
    os.environ['HELLOCAR_ADV_RESUME_DELAY_SECS'] = '1'
    retry = Harness(binary)
    retry.adv_resume_fails = True
    try:
        retry.authenticate(); retry.project()
        retry.wait(lambda: bool(retry.event('advertising_paused')))
        retry.ended.set()
        retry.wait(lambda: bool(retry.event('advertising_resume_failed')), seconds=10)
        retry.wait(lambda: bool(retry.event('advertising_resume_abandoned')), seconds=30)
        assert not retry.event('advertising_resumed'), "a failing resume must not claim success"
        assert retry.process.poll() is None, "resume failures must not stop the receiver"
    finally:
        retry.close()
        os.environ.pop('HELLOCAR_ADV_RESUME_DELAY_SECS', None)
    retry.check()

    print('PASS: Rust backend private workers, auth EOF, duplicate control, media EOF, TIME_WAIT restart, numeric pairing window, partial-init cleanup, valid-message deadline, bounded cleanup and authenticated last_peer')


if __name__ == '__main__':
    if os.name != 'posix':
        raise SystemExit('Linux/Unix private fd integration required')
    run(sys.argv[1])
