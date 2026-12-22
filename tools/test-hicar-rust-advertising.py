"""Simulated BlueZ integration test for the ER6 discovery-broadcast pause/resume.

Drives the real ``radio-worker`` binary against a private ``dbus-daemon`` that
plays ``org.bluez`` (Adapter1, AgentManager1, ProfileManager1 and an
LEAdvertisingManager1 whose Register/Unregister outcomes are scripted).

No Bluetooth adapter, hardware or vehicle is touched:
  * ``network=false`` skips the vendor hotspot (no ip/iw/wpa_ctrl),
  * ``manage_controller=false`` skips the raw mgmt socket,
  * the user-space RFCOMM listener binds L2CAP PSM 3 in the host kernel (the
    same call the worker makes on the car).

Covered here (P1-2/P1-3/P1-4 of the v16 broadcast fix), against the real worker:
  * confirmed pause / resume; duplicate pause / resume do not re-issue D-Bus;
  * a rejected UnregisterAdvertisement restores On (no fake success);
  * a timed-out unregister is PauseUnknown and a retry reconciles through
    DoesNotExist (or through a late Release callback);
  * a BlueZ-initiated Release while On reports the advertisement gone and a
    later resume registers again;
  * a rejected RegisterAdvertisement restores Off; a timed-out one is
    ResumeUnknown and a retry reconciles through AlreadyExists; a Release that
    arrives while RegisterAdvertisement is in flight voids the resume.
"""
import array
import asyncio
import json
import logging
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile

ADAPTER = '/org/bluez/hci0'
ADVERTISEMENT = '/org/hellocar/hicar/advertisement'
AGENT = '/org/hellocar/hicar/agent'
CONTROL = '/org/hellocar/hicar/profile'
BUSINESS = '/org/hellocar/hicar/business'
FE35 = '0000fe35-0000-1000-8000-00805f9b34fb'
FE36 = '0000fe36-0000-1000-8000-00805f9b34fb'


class Channel:
    """Private SOCK_SEQPACKET IPC towards the radio worker (the owner's side)."""

    def __init__(self, sock):
        self.socket = sock
        self.socket.settimeout(10)
        self.events = []
        self.next = 0

    def send(self, value):
        self.socket.sendall(json.dumps(value).encode())

    def receive(self):
        data, ancillary, flags, _ = self.socket.recvmsg(65536, socket.CMSG_SPACE(16))
        if not data:
            raise AssertionError('radio worker closed private IPC')
        descriptors = []
        for level, kind, payload in ancillary:
            if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                values = array.array('i')
                values.frombytes(payload[:len(payload) // values.itemsize * values.itemsize])
                descriptors.extend(values)
        try:
            assert not flags & (socket.MSG_TRUNC | socket.MSG_CTRUNC)
            return json.loads(data), descriptors
        except BaseException:
            for descriptor in descriptors:
                os.close(descriptor)
            raise

    def call(self, op, **fields):
        self.next += 1
        self.send(dict(op=op, id=self.next, **fields))
        while True:
            value, descriptors = self.receive()
            # Replies to the advertising ops also carry an "event" field; the request
            # id decides: a matching id is the reply, anything else is an event.
            if value.get('id') == self.next:
                for descriptor in descriptors:
                    os.close(descriptor)
                return value
            if 'event' in value:
                self.events.append((value, descriptors))
                continue
            for descriptor in descriptors:
                os.close(descriptor)
            raise AssertionError(f'unexpected radio message: {value!r}')

    def close(self):
        for _, descriptors in self.events:
            for descriptor in descriptors:
                os.close(descriptor)
        self.events.clear()
        self.socket.close()


async def mock_bluez(binary):
    from dbus_next import Message, MessageType, DBusError
    from dbus_next.aio import MessageBus
    from dbus_next.service import ServiceInterface, method, dbus_property
    from dbus_next.constants import PropertyAccess

    state = dict(register='ok', unregister='ok', register_calls=0, unregister_calls=0, mode_calls=0,
                 late_sent=False, profiles={}, unregistered_profiles=[], agents=[],
                 unregistered_agents=[])

    class Adapter(ServiceInterface):
        def __init__(self):
            super().__init__('org.bluez.Adapter1')
            self.alias = 'BlueZ 5.66'

        @dbus_property(access=PropertyAccess.READ)
        def Powered(self) -> 'b': return True

        @dbus_property(access=PropertyAccess.READ)
        def Address(self) -> 's': return '02:11:22:33:44:55'

        @dbus_property(access=PropertyAccess.READWRITE)
        def Alias(self) -> 's': return self.alias

        @Alias.setter
        def Alias(self, value: 's'): self.alias = value

    class PeerDevice(ServiceInterface):
        def __init__(self): super().__init__('org.bluez.Device1')

        @dbus_property(access=PropertyAccess.READ)
        def Paired(self) -> 'b': return False

        @dbus_property(access=PropertyAccess.READ)
        def Connected(self) -> 'b': return False

    class AgentManager(ServiceInterface):
        def __init__(self):
            super().__init__('org.bluez.AgentManager1')
            self.registered = None
            self.default = None

        @method()
        def RegisterAgent(self, path: 'o', capability: 's'):
            assert path == AGENT and capability == 'NoInputNoOutput'
            self.registered = path
            state['agents'].append(path)

        @method()
        def RequestDefaultAgent(self, path: 'o'):
            assert path == self.registered
            self.default = path

        @method()
        def UnregisterAgent(self, path: 'o'):
            assert path == self.registered
            self.registered = None
            state['unregistered_agents'].append(path)

    class ProfileManager(ServiceInterface):
        def __init__(self):
            super().__init__('org.bluez.ProfileManager1')

        @method()
        def RegisterProfile(self, path: 'o', uuid: 's', options: 'a{sv}'):
            assert path in (CONTROL, BUSINESS)
            assert uuid == (FE35 if path == CONTROL else FE36)
            # ER6 fork: ServiceRecord XML without a Channel option (no kernel RFCOMM).
            assert 'Channel' not in options
            assert options['RequireAuthentication'].value is False
            assert options['RequireAuthorization'].value is False
            assert 'NearbyServerSocket' in options['ServiceRecord'].value
            state['profiles'][path] = options

        @method()
        def UnregisterProfile(self, path: 'o'):
            assert path in state['profiles']
            del state['profiles'][path]
            state['unregistered_profiles'].append(path)

    class AdvertisingManager(ServiceInterface):
        def __init__(self, bus):
            super().__init__('org.bluez.LEAdvertisingManager1')
            self.bus = bus
            self.owner = None

        async def _release(self):
            assert self.owner
            reply = await self.bus.call(Message(destination=self.owner, path=ADVERTISEMENT,
                interface='org.bluez.LEAdvertisement1', member='Release'))
            assert reply.message_type == MessageType.METHOD_RETURN

        @method()
        async def RegisterAdvertisement(self, path: 'o', options: 'a{sv}'):
            state['register_calls'] += 1
            assert path == ADVERTISEMENT and not options
            mode = state['register']
            if mode == 'reject':
                raise DBusError('org.bluez.Error.Failed', 'synthetic rejection')
            if mode == 'exists':
                raise DBusError('org.bluez.Error.AlreadyExists', 'synthetic duplicate')
            if mode == 'timeout_then_exists':
                if not state['late_sent']:
                    state['late_sent'] = True
                    await asyncio.sleep(1.05)  # lands after the worker's 800 ms wait
                    return
                raise DBusError('org.bluez.Error.AlreadyExists', 'registered by the late call')
            if mode == 'timeout_late_ok':
                await asyncio.sleep(1.05)
                return
            if mode == 'release_before_reply':
                await self._release()
                return
            # Like BlueZ, read the advertisement properties before completing.
            reply = await self.bus.call(Message(destination=self.owner, path=path,
                interface='org.freedesktop.DBus.Properties', member='GetAll',
                signature='s', body=['org.bluez.LEAdvertisement1']))
            assert reply.message_type == MessageType.METHOD_RETURN
            props = reply.body[0]
            assert props['Type'].value == 'peripheral' and props['LocalName'].value == 'HelloCar'
            assert props['Discoverable'].value is True
            assert bytes(props['ServiceData'].value['0000fdee-0000-1000-8000-00805f9b34fb'].value) == bytes([1, 1, 1, 3, 0, 4, 10, 4, 0, 16, 7])

        @method()
        async def UnregisterAdvertisement(self, path: 'o'):
            state['unregister_calls'] += 1
            state['mode_calls'] += 1
            assert path == ADVERTISEMENT
            mode = state['unregister']
            if mode == 'reject':
                raise DBusError('org.bluez.Error.Failed', 'synthetic rejection')
            if mode == 'absent':
                raise DBusError('org.bluez.Error.DoesNotExist', 'synthetic absent')
            if mode == 'timeout_then_absent':
                if state['mode_calls'] == 1:
                    await asyncio.sleep(1.1)  # processed after the worker's 800 ms wait
                    return
                raise DBusError('org.bluez.Error.DoesNotExist', 'already removed by the late first call')
            if mode == 'late_release_timeout':
                if state['mode_calls'] == 1:
                    await asyncio.sleep(0.95)
                    await self._release()
                    return

    with tempfile.TemporaryDirectory(prefix='hellocar-advertising-bus-') as _tmp:
        daemon = subprocess.Popen(['dbus-daemon', '--session', '--nofork', '--print-address=1'],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        bus = None
        process = None
        channel = None
        try:
            address = await asyncio.wait_for(asyncio.to_thread(daemon.stdout.readline), 5)
            assert address.startswith('unix:')
            bus = await MessageBus(bus_address=address.strip(), negotiate_unix_fd=True).connect()
            await bus.request_name('org.bluez')
            adapter, agents, profiles = Adapter(), AgentManager(), ProfileManager()
            ads = AdvertisingManager(bus)
            bus.export('/org/bluez', agents)
            bus.export('/org/bluez', profiles)
            bus.export(ADAPTER, adapter)
            bus.export(ADAPTER, ads)
            bus.export(ADAPTER + '/dev_02_00_00_00_00_02', PeerDevice())

            def track_owner(message):
                if message.message_type == MessageType.METHOD_CALL and message.member == 'RegisterAdvertisement':
                    ads.owner = message.sender
            bus.add_message_handler(track_owner)

            env = dict(os.environ, DBUS_SYSTEM_BUS_ADDRESS=address.strip())
            parent, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            process = subprocess.Popen([*json.loads(os.environ.get('HELLOCAR_RUST_RUNNER', '[]')),
                binary, 'radio-worker', str(child.fileno())], pass_fds=(child.fileno(),),
                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
            child.close()
            channel = Channel(parent)
            channel.send(dict(id=0, model='00040A00', sequence=7, network=False,
                manage_controller=False, peer='02:00:00:00:00:02'))
            ready, fds = await asyncio.to_thread(channel.receive)
            assert ready['ok'] and ready['ready'] and not fds, ready
            assert ready['address'] == '02:11:22:33:44:55'
            assert adapter.alias == 'HelloCar', 'prepare() must set the adapter Alias'

            async def call(op, **fields):
                return await asyncio.to_thread(channel.call, op, **fields)

            reply = await call('activate')
            assert ads.owner and set(state['profiles']) == {CONTROL, BUSINESS}
            events = [value.get('event') for value, _ in channel.events]
            assert 'advertising_started' in events
            started = [value for value, _ in channel.events if value.get('event') == 'advertising_started'][-1]
            assert started['method'] == 'bluez'
            status = await call('status')
            assert status['active'] and status['advertising_state'] == 'on'
            assert status['advertising_paused'] is False and status['advertising_method'] == 'bluez'

            # --- 1. confirmed pause/resume, duplicate requests do not re-issue D-Bus ---
            paused = await call('advertising-pause', reason='projection')
            assert paused['event'] == 'advertising_paused' and paused['method'] == 'bluez', paused
            assert state['unregister_calls'] == 1
            status = await call('status')
            assert status['advertising_state'] == 'paused' and status['advertising_paused'] is True
            again = await call('advertising-pause', reason='projection')
            assert again['event'] == 'advertising_paused'
            assert state['unregister_calls'] == 1, 'already paused: no second unregister'
            resumed = await call('advertising-resume', reason='session_gone')
            assert resumed['event'] == 'advertising_resumed' and state['register_calls'] == 2
            twice = await call('advertising-resume', reason='session_gone')
            assert twice['event'] == 'advertising_resumed'
            assert state['register_calls'] == 2, 'already on: a duplicate resume must not register again'

            # --- 2. rejected unregister restores On: no fake success ---
            state['unregister'] = 'reject'
            failed = await call('advertising-pause', reason='projection')
            assert failed['event'] == 'advertising_pause_failed', failed
            assert failed['reason'] == 'advertising_pause_rejected' and failed['advertising_state'] == 'on', failed
            assert failed['advertising_paused'] is False
            status = await call('status')
            assert status['advertising_state'] == 'on' and status['advertising_paused'] is False
            state['unregister'] = 'ok'
            paused = await call('advertising-pause', reason='projection')
            assert paused['event'] == 'advertising_paused', 'the next pause really asks BlueZ again'
            assert state['unregister_calls'] == 3
            assert (await call('advertising-resume', reason='session_gone'))['event'] == 'advertising_resumed'

            # --- 3. timed-out unregister is unknown; a retry reconciles through DoesNotExist ---
            state['unregister'] = 'timeout_then_absent'; state['mode_calls'] = 0
            failed = await call('advertising-pause', reason='projection')
            assert failed['event'] == 'advertising_pause_failed' and failed['reason'] == 'advertising_pause_timeout', failed
            assert failed['advertising_state'] == 'pause_unknown' and failed['advertising_paused'] is False, failed
            status = await call('status')
            assert status['advertising_state'] == 'pause_unknown' and status['advertising_paused'] is False
            retried = await call('advertising-pause', reason='projection')
            assert retried['event'] == 'advertising_paused', 'DoesNotExist means already unregistered'
            assert (await call('status'))['advertising_state'] == 'paused'
            state['unregister'] = 'ok'
            assert (await call('advertising-resume', reason='session_gone'))['event'] == 'advertising_resumed'

            # --- 4. timeout + late Release confirms the pause; retry issues no second unregister ---
            state['unregister'] = 'late_release_timeout'; state['mode_calls'] = 0
            failed = await call('advertising-pause', reason='projection')
            assert failed['event'] == 'advertising_pause_failed' and failed['reason'] == 'advertising_pause_timeout', failed
            await asyncio.sleep(0.45)  # the Release arrives at ~0.95 s
            status = await call('status')  # pumping the channel also collects the event
            assert status['advertising_state'] == 'paused' and status['advertising_paused'] is True, status
            assert any(value.get('event') == 'advertising_pause_confirmed'
                       for value, _ in channel.events), 'late Release must confirm the pause'
            before = state['unregister_calls']
            paused = await call('advertising-pause', reason='projection')
            assert paused['event'] == 'advertising_paused'
            assert state['unregister_calls'] == before, 'confirmed pause: no further unregister'
            state['unregister'] = 'ok'
            assert (await call('advertising-resume', reason='session_gone'))['event'] == 'advertising_resumed'

            # --- 5. BlueZ-initiated Release while On is reported, and a pause while off is a no-op ---
            mark = len(channel.events)
            await ads._release()
            await asyncio.sleep(0.1)
            status = await call('status')
            assert status['advertising_state'] == 'off' and status['advertising_paused'] is False, status
            assert any(value.get('event') == 'advertising_released_unexpectedly'
                       for value, _ in channel.events[mark:]), 'unexpected Release must be reported'
            before = state['unregister_calls']
            paused = await call('advertising-pause', reason='projection')
            assert paused['event'] == 'advertising_paused', 'already released: pause is satisfied without I/O'
            assert state['unregister_calls'] == before
            resumed = await call('advertising-resume', reason='session_gone')
            assert resumed['event'] == 'advertising_resumed'
            assert (await call('status'))['advertising_state'] == 'on'

            # --- 6. rejected register restores Off; retry works ---
            assert (await call('advertising-pause', reason='projection'))['event'] == 'advertising_paused'
            state['register'] = 'reject'
            failed = await call('advertising-resume', reason='session_gone')
            assert failed['event'] == 'advertising_resume_failed' and failed['reason'] == 'advertising_resume_rejected', failed
            status = await call('status')
            assert status['advertising_state'] == 'off' and status['advertising_paused'] is False
            state['register'] = 'ok'
            assert (await call('advertising-resume', reason='session_gone'))['event'] == 'advertising_resumed'
            assert (await call('status'))['advertising_state'] == 'on'

            # --- 7. timed-out register is unknown; a retry reconciles through AlreadyExists ---
            assert (await call('advertising-pause', reason='projection'))['event'] == 'advertising_paused'
            state['register'] = 'timeout_then_exists'
            state['late_sent'] = False
            failed = await call('advertising-resume', reason='session_gone')
            assert failed['event'] == 'advertising_resume_failed' and failed['reason'] == 'advertising_resume_timeout', failed
            status = await call('status')
            assert status['advertising_state'] == 'resume_unknown', status
            retried = await call('advertising-resume', reason='session_gone')
            assert retried['event'] == 'advertising_resumed', 'AlreadyExists means the late register landed'
            assert (await call('status'))['advertising_state'] == 'on'
            state['register'] = 'ok'

            # --- 8. Release while RegisterAdvertisement is in flight voids the resume ---
            assert (await call('advertising-pause', reason='projection'))['event'] == 'advertising_paused'
            state['register'] = 'release_before_reply'
            mark = len(channel.events)
            failed = await call('advertising-resume', reason='session_gone')
            assert failed['event'] == 'advertising_resume_failed' and failed['reason'] == 'advertising_released', failed
            status = await call('status')
            assert status['advertising_state'] == 'off', status
            assert any(value.get('event') == 'advertising_released_unexpectedly'
                       for value, _ in channel.events[mark:])
            state['register'] = 'ok'
            assert (await call('advertising-resume', reason='session_gone'))['event'] == 'advertising_resumed'

            # --- 9. explicit close still unregisters everything ---
            await asyncio.sleep(0.3)  # let the simulated late replies settle first
            reply = await call('close')
            assert reply['ok'] and reply['closed']
            assert await asyncio.to_thread(process.wait, 8) == 0
            assert state['unregistered_agents'] == [AGENT]
            assert set(state['unregistered_profiles']) == {CONTROL, BUSINESS}
            assert not state['profiles']
            channel.close()
            channel = None
            process.stdout.close()
            process.stderr.close()
            process = None
        finally:
            if channel:
                channel.close()
            if process and process.poll() is None:
                process.kill()
                process.wait(timeout=3)
            if bus:
                bus.disconnect()
            daemon.terminate()
            try:
                daemon.wait(timeout=3)
            except subprocess.TimeoutExpired:
                daemon.kill()
                daemon.wait(timeout=3)
            if daemon.stdout:
                daemon.stdout.close()

    print(json.dumps(dict(rust_advertising_mock_bluez='passed', hardware_accessed=False,
        bluez_register_calls=state['register_calls'], bluez_unregister_calls=state['unregister_calls'],
        rejection_restores_real_state=True, timeout_stays_unknown=True, late_release_confirms=True,
        duplicate_resume_no_register=True, unexpected_release_reported=True,
        release_during_register_voids_resume=True, cleanup_unregisters=True)))


if __name__ == '__main__':
    if len(sys.argv) != 2:
        raise SystemExit('usage: test-hicar-rust-advertising.py <hellocar-binary>')
    # The scripted DBusError replies are expected outcomes; dbus_next logs each
    # exception as ERROR before turning it into the D-Bus error reply.
    logging.disable(logging.ERROR)
    asyncio.run(mock_bluez(str(Path(sys.argv[1]).resolve())))
