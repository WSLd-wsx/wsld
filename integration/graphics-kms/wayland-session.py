#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Collect matching desktop and Vulkan receipts in an admitted Wayland session."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import pwd
import re
import runpy
import select
import subprocess
import sys
import uuid

ROOT = Path(__file__).resolve().parent
runner = runpy.run_path(str(ROOT / 'run-probes.py'))
require = runner['require']
GRAPHICS = {'XDG_RUNTIME_DIR', 'XDG_DATA_DIRS', 'VK_DRIVER_FILES', 'VK_ICD_FILENAMES',
            'LD_LIBRARY_PATH', 'LIBGL_DRIVERS_PATH', 'VN_PERF', 'WSX_VENUS_DIRECT_WSI',
            'WSX_VENUS_OPAQUE_IMPORT', 'WSX_DRM_CARD', 'WSX_MUTTER_DRM_CARD',
            'AQ_DRM_DEVICES', 'KWIN_DRM_DEVICES'}


def listener(proc, runtime):
    sockets = set()
    for fd in (proc / 'fd').iterdir():
        try:
            match = re.fullmatch(r'socket:\[([0-9]+)\]', os.readlink(fd))
        except FileNotFoundError:
            continue
        if match:
            sockets.add(match[1])
    paths = []
    for line in (proc / 'net/unix').read_text().splitlines():
        fields = line.split(maxsplit=7)
        if len(fields) != 8 or fields[6] not in sockets or fields[3:6] != ['00010000', '0001', '01']:
            continue
        path = Path(fields[7])
        if path.parent == runtime and path.name.startswith('wayland-') and path.is_socket():
            paths.append(path)
    require(len(paths) == 1, 'Expected one compositor-owned Wayland listener')
    return paths[0]


def locate(instance, card, executable, procfs=Path('/proc')):
    uid = os.geteuid()
    matches = []
    marker = ('WSX_DESKTOP_INSTANCE=' + instance).encode()
    for proc in procfs.glob('[0-9]*'):
        try:
            if proc.stat().st_uid != uid or (proc / 'exe').readlink().name != executable:
                continue
            fields = (proc / 'environ').read_bytes().split(b'\0')
            if marker not in fields:
                continue
        except (FileNotFoundError, PermissionError, ProcessLookupError):
            continue
        matches.append((proc, fields))
    require(len(matches) == 1, 'Expected one compositor for this user and WSX instance')
    proc, fields = matches[0]
    env = {}
    for item in fields:
        name, sep, value = item.partition(b'=')
        key = os.fsdecode(name)
        if sep and key in GRAPHICS:
            require(key not in env, 'Duplicate compositor graphics variable')
            env[key] = os.fsdecode(value)
    env.setdefault('WSX_DRM_CARD', card)
    require(str(runner['primary_card'](env)) == card, 'Compositor device mismatch')
    runtime = Path(env['XDG_RUNTIME_DIR'])
    require(runtime.is_absolute() and not runtime.is_symlink() and runtime.stat().st_uid == uid
            and not runtime.stat().st_mode & 0o077, 'Expected a private compositor runtime')
    path = listener(proc, runtime)
    meta = path.lstat()
    require(not path.is_symlink() and meta.st_uid == uid, 'Wrong compositor socket owner')
    env.update(PATH='/usr/bin:/bin', HOME=pwd.getpwuid(uid).pw_dir,
               WSX_DESKTOP_INSTANCE=instance, WAYLAND_DISPLAY=path.name)
    return int(proc.name), env, (meta.st_dev, meta.st_ino)


def collect(instance, card, executable, binaries):
    observer = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    uid = os.geteuid()
    value = uuid.UUID(instance)
    require(uid and value.int and str(value) == instance, 'Expected a non-root session and canonical UUID')
    require(binaries.is_absolute() and binaries.is_dir(), 'Use an absolute probe directory')
    node = runner['primary_card']({'WSX_DRM_CARD': card})
    runner['session_device'](value, node)
    selected = locate(instance, card, executable)
    pid, env, _ = selected
    fd = os.pidfd_open(pid)
    try:
        poll = select.poll()
        poll.register(fd, select.POLLIN)

        def verify():
            require(locate(instance, card, executable) == selected and not poll.poll(0),
                    'Compositor or listener changed')

        def probe(name, *args):
            verify()
            return json.loads(subprocess.check_output([sys.executable, '-I', ROOT / name, *args],
                                                      env=env, stdin=subprocess.DEVNULL))

        witness = probe('desktop-processes.py', str(pid))
        require(witness['processes'] == {executable: pid}, 'Unexpected compositor process')
        result = probe('run-probes.py', 'wayland', '--bin-dir', binaries)
        verify()
        require(result['probes'][0]['lines'][0] == f'Wayland peer pid={pid} uid={uid}',
                'Wayland peer changed')
        require(all(witness[k] == result[k] for k in ('instance', 'kernel', 'card', 'render', 'nodes'))
                and witness['observer_sha256']['run-probes.py'] == result['observer_sha256']['run-probes.py'],
                'Session or runner changed between observations')
        require(observer == hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                'Wayland session observer changed')
        for record in (witness, result):
            record['wayland_session_sha256'] = observer
        return {'desktop-processes': witness, 'gpu-wayland': result}
    finally:
        os.close(fd)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('instance')
    parser.add_argument('card')
    parser.add_argument('compositor', help='Executable basename of the admitted compositor')
    parser.add_argument('--bin-dir', type=Path, required=True)
    args = parser.parse_args()
    try:
        print(json.dumps(collect(args.instance, args.card, args.compositor, args.bin_dir)))
    except (IndexError, KeyError, OSError, ValueError, subprocess.CalledProcessError) as exc:
        parser.error(str(exc))
