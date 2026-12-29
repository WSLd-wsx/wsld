#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run isolated graphics probes on an already admitted Guest device."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import uuid


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def identity():
    require(os.geteuid() != 0, 'Run as the admitted non-root user')
    session = os.environ['WSX_DESKTOP_INSTANCE']
    value = uuid.UUID(session)
    require(str(value) == session and value.int, 'Invalid session UUID')
    active = Path('/sys/module/wsx_sectionfs/parameters/sessions').read_text().splitlines()
    require(sum(line.split()[1:] == [value.hex, 'active'] for line in active) == 1, 'Inactive session')
    card = Path(os.environ['WSX_DRM_CARD'])
    require(re.fullmatch('/dev/dri/card[0-9]+', str(card)), 'Invalid primary node')
    root = Path('/sys/class/drm') / card.name
    peers = list((root / 'device/drm').glob('renderD[0-9]*'))
    require(len(peers) == 1, 'Missing or ambiguous render node')
    render = card.with_name(peers[0].name)
    numbers = []
    for node in (card, render):
        meta = node.lstat()
        number = f'{os.major(meta.st_rdev)}:{os.minor(meta.st_rdev)}'
        require(stat.S_ISCHR(meta.st_mode) and
                (root / 'device/drm' / node.name / 'dev').read_text().strip() == number,
                'Device node identity mismatch')
        numbers.append(number)
    return dict(instance=session, kernel=os.uname().release, card=str(card), render=str(render), nodes=numbers)


def plan(stage, session):
    card, render = session['card'], session['render']
    if stage == 'kms':
        return [('dumb', card), ('gbm-share', card, '7f57535800000001'), ('vulkan-dmabuf', render),
                ('cpu-scanout', '--isolated-inactive-card', card, '--exercise')]
    if stage == 'x11':
        return [('dri3', render), ('vulkan-xcb', render)]
    raise ValueError('Unknown stage')


def run(args):
    session = identity()
    env = os.environ.copy()
    if args.stage == 'kms':
        require(args.isolated_inactive_card, 'KMS requires an explicitly isolated inactive card')
        for key in ('DISPLAY', 'XAUTHORITY', 'WAYLAND_DISPLAY'):
            env.pop(key, None)
    else:
        require(not args.isolated_inactive_card and re.fullmatch(r':[0-9]+', env.get('DISPLAY', '')),
                'Use an isolated local X server')
    require(args.marker_directory.is_absolute() and args.marker_directory.is_dir(), 'Invalid marker directory')
    marker = args.marker_directory / ('wsx-pattern-' + session['instance'])
    require(not os.path.lexists(marker), 'Existing test marker')
    env['WSX_PATTERN_MARKER'] = str(marker)
    receipt = {**session, 'stage': args.stage, 'probes': []}
    for name, *arguments in plan(args.stage, session):
        require(identity() == session, 'Session or device changed')
        binary = args.bin_dir.resolve(strict=True) / name
        require(binary.is_file() and not binary.is_symlink(), 'Missing or indirect probe ' + name)
        digest = hashlib.sha256(binary.read_bytes()).hexdigest()
        result = subprocess.run([binary, *arguments], env=env, stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, text=True, check=False)
        print(result.stdout, end='', file=sys.stderr, flush=True)
        require(result.returncode == 0 and 'PASS ' in result.stdout, 'Probe failed: ' + name)
        receipt['probes'].append(dict(name=name, sha256=digest, status=result.returncode,
                                      lines=result.stdout.splitlines()))
    require(identity() == session and not os.path.lexists(marker), 'Unconfirmed session or marker cleanup')
    print(json.dumps(receipt, separators=(',', ':')))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('stage', choices=('kms', 'x11'))
    parser.add_argument('--isolated-inactive-card', action='store_true')
    parser.add_argument('--bin-dir', required=True, type=Path)
    parser.add_argument('--marker-directory', required=True, type=Path)
    try:
        run(parser.parse_args())
    except (KeyError, ValueError, OSError) as exc:
        parser.error(str(exc))
