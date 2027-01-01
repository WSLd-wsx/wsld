#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check the target distro's loader with trusted, pinned probes and no display or device arguments."""
import argparse
from contextlib import ExitStack
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import stat
import subprocess


KMS = {'dumb', 'cpu-scanout', 'gbm-share', 'dri3', 'vulkan-dmabuf', 'vulkan-xcb'}


def local_jobs(jobs, registration, kernel):
    """Match the current WSL environment without inferring a distro from os-release."""
    if not registration or 'microsoft' not in kernel.lower():
        raise ValueError('Expected a WSL registration and kernel')
    matched = [job for job in jobs if job['case']['distro'] == registration]
    if not matched:
        raise ValueError(f'No scheduled registration matches {registration}')
    selected = [job for job in matched if job['case']['kernel'] == kernel]
    if not selected:
        raise ValueError(f'No scheduled kernel matches {kernel} for {registration}')
    return selected


def pins(jobs, distro):
    selected = {}
    if not isinstance(jobs, list) or not jobs:
        raise ValueError('Expected a nonempty verified schedule')
    for job in jobs:
        case = job['case']
        if distro is not None and case['distro'] != distro:
            continue
        expected = set()
        if {'kms_suites', 'required_layouts', 'required_probes'} & case.keys():
            expected.update(KMS)
        if case.get('wayland'):
            expected.add('vulkan-wayland')
        hashes = case.get('probe_sha256', {})
        if not isinstance(hashes, dict) or set(hashes) != expected:
            raise ValueError('Missing or unexpected probe pins')
        for name, digest in hashes.items():
            if not re.fullmatch('[0-9a-f]{64}', digest) or selected.setdefault(name, digest) != digest:
                raise ValueError(f'Invalid or conflicting digest for {name}')
    if not selected:
        raise ValueError('No scheduled probes for this selection')
    return selected


def verify(stream, name, digest):
    stream.seek(0)
    value = hashlib.sha256()
    for chunk in iter(lambda: stream.read(65536), b''):
        value.update(chunk)
    if value.hexdigest() != digest:
        raise ValueError(f'Probe changed: {name}')


def check(directory, jobs, distro=None):
    if os.geteuid() == 0:
        raise ValueError('Run probe startup checks as a non-root user')
    selected = pins(jobs, distro)
    streams = {}
    with ExitStack() as stack:
        # Verify the entire selection before running anything. Execute from
        # the same open descriptors, even if a directory entry is replaced.
        for name, digest in sorted(selected.items()):
            path = directory / name
            if not stat.S_ISREG(path.lstat().st_mode):
                raise ValueError(f'Expected a regular probe file: {name}')
            fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
            stream = stack.enter_context(os.fdopen(fd, 'rb'))
            meta = os.fstat(fd)
            if not stat.S_ISREG(meta.st_mode) or meta.st_mode & (stat.S_ISUID | stat.S_ISGID):
                raise ValueError(f'Invalid probe mode: {name}')
            verify(stream, name, digest)
            streams[name] = stream
        for name, stream in streams.items():
            fd = stream.fileno()
            try:
                result = subprocess.run([name], executable=f'/proc/self/fd/{fd}', pass_fds=(fd,),
                                        stdin=subprocess.DEVNULL, capture_output=True, timeout=10,
                                        env={'LC_ALL': 'C', 'LD_BIND_NOW': '1'})
            except (OSError, subprocess.TimeoutExpired) as exc:
                raise ValueError(f'{name} failed to start: {exc}') from exc
            if result.returncode != 2 or result.stdout or not result.stderr.startswith(f'Usage: {name} '.encode()):
                detail = result.stderr[:512].decode('utf-8', errors='replace').strip()
                raise ValueError(f'{name} startup failed (status {result.returncode}): {detail}')
        for name, stream in streams.items():
            verify(stream, name, selected[name])
            if not os.path.samestat(os.fstat(stream.fileno()), (directory / name).lstat()):
                raise ValueError(f'Probe replaced: {name}')
    return selected


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('schedule', type=Path)
    parser.add_argument('--bin-dir', type=Path, required=True)
    source = parser.add_mutually_exclusive_group()
    source.add_argument('--distro', help='Select a planned registration for a portability check')
    source.add_argument('--local-wsl', action='store_true', help='Match the current WSL registration and kernel')
    args = parser.parse_args()
    try:
        jobs = json.loads(args.schedule.read_bytes())
        registration = os.environ.get('WSL_DISTRO_NAME')
        kernel = platform.release()
        if args.local_wsl:
            jobs = local_jobs(jobs, registration, kernel)
        selected = check(args.bin_dir, jobs, args.distro)
        print(json.dumps(dict(scope='probe startup only', kernel=kernel, registration=registration,
                              local_wsl=args.local_wsl, planned_distro=registration if args.local_wsl else args.distro,
                              uid=os.geteuid(),
                              system=platform.freedesktop_os_release().get('PRETTY_NAME'),
                              libc=os.confstr('CS_GNU_LIBC_VERSION'), probe_sha256=selected), indent=2))
    except (AttributeError, KeyError, OSError, TypeError, ValueError) as exc:
        parser.error(str(exc))
