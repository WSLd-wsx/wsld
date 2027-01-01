#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Observe explicitly selected desktop processes without changing the session."""
import argparse
from contextlib import ExitStack
import hashlib
import json
import os
from pathlib import Path
import runpy
import select
import time

runner = runpy.run_path(str(Path(__file__).with_name('run-probes.py')))
identity = runner['identity']
require = runner['require']


def sample(pid, instance, uid):
    root = Path('/proc') / str(pid)
    require(root.stat().st_uid == uid, 'Wrong process owner')
    marker = ('WSX_DESKTOP_INSTANCE=' + instance).encode()
    require(marker in (root / 'environ').read_bytes().split(b'\0'), 'Wrong desktop instance')
    exe = (root / 'exe').readlink()
    require(exe.is_absolute() and not exe.name.endswith(' (deleted)'), 'Invalid executable')
    return exe.name


def observe(pids):
    session = identity()
    source = Path(__file__).read_bytes()
    uid = os.geteuid()
    require(len(set(pids)) == len(pids) and pids and min(pids) > 0, 'Invalid desktop PIDs')
    with ExitStack() as stack:
        poll = select.poll()
        for pid in pids:
            fd = os.pidfd_open(pid)
            stack.callback(os.close, fd)
            poll.register(fd, select.POLLIN)
        def snapshot():
            names = [sample(pid, session['instance'], uid) for pid in pids]
            require(len(set(names)) == len(names), 'Duplicate executable')
            return dict(zip(names, pids))
        processes = snapshot()
        start = time.monotonic_ns()
        require(not poll.poll(3000), 'Desktop process exited')
        elapsed = time.monotonic_ns() - start
        require(snapshot() == processes and identity() == session and not poll.poll(0),
                'Desktop process or device changed')
        require(Path(__file__).read_bytes() == source, 'Desktop observer changed')
        session['observer_sha256']['desktop-processes.py'] = hashlib.sha256(source).hexdigest()
        return dict(session, uid=uid, processes=processes, elapsed_ns=elapsed)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('pids', nargs='+', type=int)
    try:
        print(json.dumps(observe(parser.parse_args().pids)))
    except (KeyError, ValueError, OSError, OverflowError) as exc:
        parser.error(str(exc))
