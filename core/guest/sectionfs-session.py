"""Own one authenticated SectionFS session for the lifetime of a desktop."""
import contextlib
import json
import os
from pathlib import Path
import runpy
import secrets
import select
import shutil
import socket
import struct
import subprocess
import sys
import time
import uuid

ROOT = Path(__file__).resolve().parent
SYS = Path('/sys')
RUN = Path('/run/wsx')


MULTI = 'sectionfs-multi-session-v1'


def registry(params):
    flag = params / 'multi_session'
    if not flag.exists() or flag.read_text().strip() == 'N':
        return None
    if flag.read_text().strip() != 'Y':
        raise RuntimeError('Unknown SectionFS module mode')
    records = {}
    slots = set()
    for line in (params / 'sessions').read_text().splitlines():
        number, name, state = line.split()
        slot = int(number)
        identity = uuid.UUID(hex=name)
        if (not 0 <= slot < 15 or slot in slots or identity in records or
                not identity.int or identity.hex != name or state not in ('active', 'pending')):
            raise RuntimeError('Invalid SectionFS session registry')
        slots.add(slot)
        records[identity] = (slot, state)
    return records


def controller(instance):
    module = SYS / 'module/wsx_sectionfs'
    params = module / 'parameters'
    records = registry(params)
    if ((params / 'session_mode').read_text().strip() != 'Y' or
            (module / 'initstate').read_text().strip() != 'live'):
        raise RuntimeError('Unexpected SectionFS module session')
    if records is None:
        if (params / 'wsx_sectionfs_instance').read_text().strip() != instance.hex:
            raise RuntimeError('Unexpected SectionFS module session')
        return module, 0, False
    if instance not in records or records[instance][1] != 'active':
        raise RuntimeError('Missing active SectionFS session')
    return module, records[instance][0], True


def card_for(instance):
    module, slot, multi = controller(instance)
    carrier = SYS / 'devices' / ('wsx-d1-native' + (f'.{slot}' if slot else ''))
    domain = f'{0xfff0 + slot:04x}'
    cards = []
    for card in (SYS / 'class/drm').glob('card[0-9]*'):
        if not card.name[4:].isdigit():
            continue
        device = (card / 'device').resolve(strict=True)
        if device == carrier / f'pci{domain}:00/{domain}:00:00.0':
            if ((device / 'subsystem').resolve(strict=True) != SYS / 'bus/pci'
                    or (device / 'vendor').read_text().strip() != '0x1af4'
                    or (device / 'device').read_text().strip() != '0x1050'):
                continue
        elif multi or device.parent != carrier or not device.name.startswith('wsx-virtio-msg.'):
            continue
        if (carrier / 'module').resolve(strict=True) == module:
            cards.append('/dev/dri/' + card.name)
    if len(cards) != 1:
        raise RuntimeError('Expected a unique instance-bound SectionFS primary node')
    return cards[0]


def bind_broker(directory, tools):
    server = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    with server:
        path = str(directory / 'files')
        shutil.copyfile(tools / 'wsx-sectionfs-broker', directory / 'broker')
        (directory / 'broker').chmod(0o700)
        server.bind(path)
        server.listen(1)
        server.settimeout(35)
        key = secrets.token_bytes(32)
        sys.stdout.buffer.write(key)
        sys.stdout.buffer.flush()
        sock, _ = server.accept()
    if struct.unpack('3i', sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))[1]:
        sock.close()
        raise RuntimeError('Unexpected file service uid')
    sock.sendall(key)
    return sock


def spawn(program, args, channels, **kwargs):
    # The child receives exactly the authenticated endpoints at FDs 3 and 4.
    fds = [channel.fileno() for channel in channels]
    return subprocess.Popen([sys.executable, '-I', '-c', """
import os,sys,fcntl
n=int(sys.argv[1])
fds=[fcntl.fcntl(int(v),fcntl.F_DUPFD_CLOEXEC,5) for v in sys.argv[2:2+n]]
for target,fd in enumerate(fds,3):
    os.dup2(fd,target)
os.execv(sys.argv[n+2],sys.argv[n+2:])
""", str(len(fds)), *map(str, fds), str(program), *args], pass_fds=fds, **kwargs)


def monitor(instance, owner, relay, call, root=ROOT):
    deadline = time.monotonic() + 150
    started = False
    unavailable_since = None
    descriptor = RUN / (instance.hex + '.json')
    prepared = False
    while True:
        if owner.poll() is not None or relay.poll() is not None:
            if descriptor.exists():
                receipt = call('session.stop', {'instance': str(instance)})
                if (receipt.get('instance') != str(instance) or
                        receipt.get('session_retired') is not True):
                    raise RuntimeError('Unconfirmed Guest cleanup after SectionFS transport failure')
            raise RuntimeError('Transport exited before desktop shutdown')
        stop_requested = (root / 'sectionfs.stop').is_file()
        status_known = False
        # A failed input listener can cancel startup before Guest preparation.
        # Never infer this from a missing descriptor, or accept a cancellation
        # after observing one. The transport must still drain in serve().
        cancel = root / 'sectionfs.cancel-before-prepare'
        if stop_requested and not prepared and cancel.is_file():
            if cancel.read_bytes() == str(instance).encode('ascii'):
                for path in (descriptor, RUN / (instance.hex + '.owner.json')):
                    try:
                        path.lstat()
                    except FileNotFoundError:
                        continue
                    break
                else:
                    return
        if descriptor.exists():
            prepared = True
            state = call('session.status', {'instance': str(instance)})
            if state.get('instance') != str(instance):
                raise RuntimeError('Guest returned another session')
            if state['state'] in ('running', 'starting', 'stopping'):
                started = True
                status_known = True
            failed = state['state'] == 'failed'
            if failed or (started and (state['state'] == 'stopped' or stop_requested)):
                receipt = call('session.stop', {'instance': str(instance)})
                if (receipt.get('instance') != str(instance) or
                        receipt.get('session_retired') is not True or
                        receipt.get('gpu_retired') is not False or
                        receipt.get('session_result') not in ('stopped', 'failed')):
                    raise RuntimeError('Unconfirmed Guest retirement')
                if (RUN / (instance.hex + '.owner.json')).exists():
                    raise RuntimeError('Desktop processes have not retired')
                if failed or receipt['session_result'] == 'failed':
                    raise RuntimeError('Desktop unit failed')
                return
        # A transient loss of status cannot prove logout or GPU retirement.
        if status_known:
            unavailable_since = None
        elif started:
            now = time.monotonic()
            if unavailable_since is None:
                unavailable_since = now
            if now - unavailable_since >= 10:
                raise TimeoutError('Desktop status unavailable during stop' if stop_requested
                                   else 'Desktop status unavailable')
        if not started and time.monotonic() > deadline:
            raise TimeoutError('Desktop transition timed out')
        time.sleep(0.5)


def control_stream(port):
    """Only connection setup can fall back. Never replay a published slot."""
    if port is None:
        return None
    if not 0 < port < 0xffffffff:
        raise ValueError('Invalid SectionFS control port')
    try:
        stream = socket.socket(socket.AF_VSOCK, socket.SOCK_STREAM)
    except (AttributeError, OSError):
        return None
    try:
        stream.settimeout(3)
        stream.connect((socket.VMADDR_CID_HOST, port))
        nonce = secrets.token_bytes(32)
        stream.sendall(nonce)
    except OSError:
        stream.close()
        return None
    try:
        sys.stdout.buffer.write(b'WSX-SECTIONFS-VSOCK-CONTROL-V1!!' + nonce)
        sys.stdout.buffer.flush()
        if not select.select([sys.stdin], [], [], 6)[0] or os.read(0, 1) != b'V':
            raise RuntimeError('Unconfirmed SectionFS control channel')
        stream.setblocking(True)
        return stream
    except BaseException:
        stream.close()
        raise


def finish_session(instance, multi, run):
    """A shared provider remains available for its peers and future launches."""
    if multi:
        records = registry(SYS / 'module/wsx_sectionfs/parameters')
        if records is None or instance in records:
            raise RuntimeError('SectionFS session release not confirmed')
    else:
        controller(instance)
        run(['/usr/bin/rmmod', 'wsx_sectionfs'])
        if (SYS / 'module/wsx_sectionfs').exists():
            raise RuntimeError('SectionFS owner still loaded')


def serve(instance, tools, port=None):
    if not instance.int or os.geteuid() or not tools.is_absolute():
        raise ValueError('Invalid Guest session parameters')
    profile = json.loads((ROOT / 'wsx-runtime.json').read_text())
    if profile.get('guest_protocol_major') != 2:
        raise RuntimeError('SectionFS requires a pinned Guest adapter')
    ctl = runpy.run_path(str(ROOT / 'desktop-control.py'))
    reuse = runpy.run_path(str(ROOT / 'module-reuse.py'))
    group = ROOT / 'module-group'
    pin = profile['sectionfs']['module_sha256']
    admission = reuse['check'](ROOT, None, manifest_digest=pin)
    if admission.get('transport') != 'sectionfs-v1':
        raise RuntimeError('Incorrect module transport')
    multi = profile['sectionfs'].get('concurrency') == MULTI
    if multi and not admission.get('sectionfs_multi_session'):
        raise RuntimeError('Missing paired SectionFS multi-session module')
    if not multi and 'wsx_sectionfs' in admission['loaded']:
        raise RuntimeError('A legacy session requires exclusive module ownership')
    directory = Path('/mnt/wsl') / ('wsx-' + instance.hex)
    directory.mkdir(mode=0o700)
    try:
        with contextlib.ExitStack() as setup:
            stream = control_stream(port)
            if stream is not None:
                setup.enter_context(stream)
            broker = setup.enter_context(bind_broker(directory, tools))
            for name, file in reuse['SECTIONFS']:
                if name not in admission['loaded']:
                    args = []
                    if name == 'wsx_sectionfs':
                        args = ['session_mode=1', 'multi_session=1'] if multi else [
                            'session_mode=1', 'wsx_sectionfs_instance=' + instance.hex,
                            'd1_opaque=' + str(int(profile['sectionfs']['opaque']))]
                    ctl['run'](['/usr/bin/insmod', str(group / file), *args])
            if len(reuse['inspect_loaded'](ROOT, group, reuse['SECTIONFS'])) != 5:
                raise RuntimeError('Incomplete module activation')
            if multi:
                params = SYS / 'module/wsx_sectionfs/parameters'
                records = registry(params)
                if records is None or instance in records:
                    raise RuntimeError('Incompatible or duplicate SectionFS session')
            else:
                controller(instance)
            a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            with a, b:
                relay = spawn(tools / 'wsx-sectionfs-relay', [instance.hex], [broker, a],
                              stdin=stream, stdout=stream)
                args = ['--' + MULTI, instance.hex, str(int(profile['sectionfs']['opaque']))] if multi else ['--session']
                owner = spawn(tools / 'wsx-sectionfs-owner', args, [b],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        try:
            if not select.select([owner.stdout], [], [], 45)[0] or owner.stdout.readline() != b'ready\n':
                raise RuntimeError('Guest DRM registration failed')
            card = card_for(instance)
            pending = ROOT / 'sectionfs.ready.tmp'
            with pending.open('x') as f:
                json.dump({'instance': str(instance), 'card': card}, f)
            pending.rename(ROOT / 'sectionfs.ready')
            monitor(instance, owner, relay, lambda op, args: ctl['guest_call'](op, args, str(instance)))
        finally:
            if owner.poll() is None:
                with contextlib.suppress(BrokenPipeError):
                    owner.stdin.write(b'stop\n')
                    owner.stdin.close()
            if owner.wait(timeout=45) or owner.stdout.read() != b'stopped\n' or relay.wait(timeout=20):
                raise RuntimeError('Unconfirmed SectionFS drain')
            finish_session(instance, multi, ctl['run'])
    finally:
        for name in ('broker', 'files'):
            (directory / name).unlink(missing_ok=True)
        directory.rmdir()


if __name__ == '__main__':
    serve(uuid.UUID(sys.argv[1]), Path(sys.argv[2]), int(sys.argv[3]) if len(sys.argv) == 4 else None)
