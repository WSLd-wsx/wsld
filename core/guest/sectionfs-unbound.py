"""Probe SectionFS state and recover a matching, disconnected session."""
import errno
import fcntl
from pathlib import Path
import os
import subprocess
import sys
import time
import uuid


def unbound(instance, root=Path('/')):
    identity = uuid.UUID(instance)
    if not identity.int:
        return False
    for name in ('sys/module/wsx_sectionfs', 'sys/devices/wsx-d1-native',
                 'dev/wsx_d1_drm', 'run/seatd.sock',
                 'mnt/wsl/wsx-' + identity.hex, 'sys/module/wsx_virtio_msg_pci'):
        path = root / name
        if path.exists() or path.is_symlink():
            return False
    return not any((root / 'run/wsx').glob('*.json')) and not any(
        (root / 'sys/bus/platform/devices').glob('wsx-virtio-msg.*'))


def removed(instance, root=Path('/')):
    if not unbound(instance, root):
        return False
    modules = root / 'sys/module'
    if not modules.is_dir() or any((modules / name).exists() for name in (
            'virtio_gpu', 'virtio_msg', 'virtio_dma_buf', 'drm_kms_helper')):
        return False
    return not (root / 'sys/devices/wsx-d1-native').exists() and not any(
        (root / 'mnt/wsl').glob('wsx-*'))


class RecoveryPending(RuntimeError):
    pass


def shared_state(identity, params):
    states = {}
    slots = set()
    for line in (params / 'sessions').read_text().splitlines():
        number, name, state = line.split()
        slot = int(number)
        if (not 0 <= slot < 15 or slot in slots or name in states or
                uuid.UUID(name).hex != name or state not in ('active', 'pending')):
            raise RuntimeError('Invalid SectionFS recovery registry')
        states[name] = state
        slots.add(slot)
    return states.get(identity.hex)


def shared_unbound(identity, root, params):
    return (shared_state(identity, params) is None and
            not (root / 'run/seatd.sock').exists() and
            not any((root / 'run/wsx').glob('*.json')) and
            not (root / 'mnt/wsl' / ('wsx-' + identity.hex)).exists())


def recover_once(instance, root):
    identity = uuid.UUID(instance)
    if not identity.int:
        return False
    module = root / 'sys/module/wsx_sectionfs'
    if not module.exists():
        return unbound(instance, root)
    params = module / 'parameters'
    multi = ((params / 'multi_session').is_file() and
             (params / 'multi_session').read_text().strip() == 'Y')
    if ((not multi and (params / 'wsx_sectionfs_instance').read_text().strip() != identity.hex) or
            (params / 'session_mode').read_text().strip() != 'Y'):
        return False
    if multi:
        state = shared_state(identity, params)
        if state is None:
            return shared_unbound(identity, root, params)
        if state != 'pending':
            raise RecoveryPending('The SectionFS session is still active')
    # A stopped provider may retain just its root carrier. Only the new
    # driver can prove final parent release under its serialization lock.
    carrier = root / 'sys/devices/wsx-d1-native'
    pending = params / 'parent_pending'
    if ((root / 'run/seatd.sock').exists() or
            (not multi and carrier.exists() and not (pending.is_file() and pending.read_text().strip() == 'Y'
                                       and (carrier / 'module').resolve() == module.resolve())) or
            any((root / 'run/wsx').glob('*.json')) or
            (not multi and any((root / 'sys/bus/platform/devices').glob('wsx-virtio-msg.*')))):
        raise RecoveryPending('Guest device or session teardown is still in progress')
    # _IOW('D', 5, char[32]). The driver checks this same ID under its lock.
    fd = os.open(root / 'dev/wsx_d1_drm', os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    try:
        try:
            fcntl.ioctl(fd, 0x40204405, identity.hex.encode('ascii'))
        except OSError as error:
            if error.errno == errno.EBUSY:
                raise RecoveryPending('SectionFS recovery blocked by retained Guest leases or unfinished device teardown') from error
            if error.errno == errno.ENOTTY:
                raise SystemExit('Loaded SectionFS module does not support session recovery') from error
            raise
    finally:
        os.close(fd)
    if multi:
        if not shared_unbound(identity, root, params):
            raise RecoveryPending('SectionFS session release is still pending')
        return True
    if carrier.exists() or carrier.is_symlink():
        raise RecoveryPending('SectionFS carrier release is still pending')
    subprocess.run(['/usr/bin/rmmod', 'wsx_sectionfs'], check=True)
    return unbound(instance, root)


def recover(instance, root=Path('/')):
    # Session stop can take 120 seconds, followed by owner and relay exit.
    deadline = time.monotonic() + 190
    while True:
        try:
            return recover_once(instance, root)
        except RecoveryPending as error:
            if time.monotonic() >= deadline:
                raise SystemExit(str(error)) from error
            time.sleep(0.25)


if __name__ == '__main__':
    mode = sys.argv[2]
    if mode == 'recover':
        current = subprocess.check_output(['wslinfo', '--vm-id', '-n'], text=True)
        if uuid.UUID(current.strip()) != uuid.UUID(sys.argv[3]):
            raise SystemExit('WSL VM changed before SectionFS recovery')
    check = {'probe-removed': removed, 'probe-unbound': unbound, 'recover': recover}[mode]
    if check(sys.argv[1]):
        print('unbound')
    elif mode.startswith('probe-'):
        print('retained')
    else:
        raise SystemExit('SectionFS device or session is still present')
