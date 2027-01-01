#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run isolated graphics probes on an already admitted Guest device."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import signal
import stat
import subprocess
import sys
import uuid


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def primary_card(env):
    cards = {env[key] for key in ('WSX_DRM_CARD', 'WSX_MUTTER_DRM_CARD', 'AQ_DRM_DEVICES', 'KWIN_DRM_DEVICES')
             if key in env}
    require(len(cards) == 1, 'Missing or conflicting primary device selection')
    card = cards.pop()
    require(re.fullmatch('/dev/dri/card[0-9]+', card), 'Invalid primary node')
    return Path(card)


def session_device(session, card, sysfs=Path('/sys')):
    """Bind the admitted session slot to this PCI device before touching DRM."""
    slots = set()
    sessions = {}
    records = sysfs / 'module/wsx_sectionfs/parameters/sessions'
    for line in records.read_text().splitlines():
        number, name, state = line.split()
        slot = int(number)
        value = uuid.UUID(name)
        require(0 <= slot < 15 and slot not in slots and value.int and name == value.hex
                and value not in sessions and state in ('active', 'pending'), 'Invalid session registry')
        slots.add(slot)
        sessions[value] = (slot, state)
    slot, state = sessions.get(session, (None, None))
    require(state == 'active', 'Inactive session')
    carrier = 'wsx-d1-native' + (f'.{slot}' if slot else '')
    domain = f'{0xfff0 + slot:04x}'
    expected = sysfs / 'devices' / carrier / f'pci{domain}:00' / f'{domain}:00:00.0'
    device = (sysfs / 'class/drm' / card.name / 'device').resolve(strict=True)
    require(device == expected, 'DRM card belongs to a different session')
    return device


def loaded_module_notes(sysfs=Path('/sys')):
    """Observe the exact live builds, including the shared providers."""
    result = {}
    for filename in ('drm_kms_helper.ko', 'virtio_dma_buf.ko', 'virtio_msg.ko',
                     'virtio-gpu.ko', 'wsx_sectionfs.ko'):
        root = sysfs / 'module' / filename[:-3].replace('-', '_')
        require((root / 'initstate').read_text().strip() == 'live', f'Inactive module {filename}')
        note = (root / 'notes/.note.gnu.build-id').read_bytes()
        require(len(note) >= 20 and note[12:16] == b'GNU\0', f'Invalid build note for {filename}')
        result[filename] = note.hex()
    return result


def identity():
    require(os.geteuid() != 0, 'Run as the admitted non-root user')
    session = os.environ['WSX_DESKTOP_INSTANCE']
    value = uuid.UUID(session)
    require(str(value) == session and value.int, 'Invalid session UUID')
    card = primary_card(os.environ)
    device = session_device(value, card)
    peers = list((device / 'drm').glob('renderD[0-9]*'))
    require(len(peers) == 1, 'Missing or ambiguous render node')
    render = card.with_name(peers[0].name)
    numbers = []
    for node in (card, render):
        meta = node.lstat()
        number = f'{os.major(meta.st_rdev)}:{os.minor(meta.st_rdev)}'
        require(stat.S_ISCHR(meta.st_mode) and
                (device / 'drm' / node.name / 'dev').read_text().strip() == number,
                'Device node identity mismatch')
        numbers.append(number)
    return dict(instance=session, kernel=os.uname().release, card=str(card), render=str(render), nodes=numbers,
                loaded_module_notes=loaded_module_notes(),
                observer_sha256={'run-probes.py': hashlib.sha256(Path(__file__).read_bytes()).hexdigest()})


def plan(stage, session, linear=False, packed=False, delayed=False, pan=False, fenced=False, channels=False,
         layouts=False, direct=False, gbm_implicit=False, rgb30=False, direct_rgb30=False, gbm_rgb30=False, gbm_implicit_rgb30=False, handoff=False,
         direct_after_exit=False, indexed=False, unorm16=False, direct_late_import=False, rgb4444=False, rgb5551=False,
         direct_imported=False):
    require(not direct_imported or (stage == 'kms' and (direct or direct_rgb30) and not direct_after_exit),
            '--direct-imported requires a live direct suite')
    require(not direct_late_import or direct_after_exit, '--direct-late-import requires --direct-after-exit')
    require(not direct_after_exit or (stage == 'kms' and (direct or direct_rgb30)),
            '--direct-after-exit requires a direct KMS suite')
    card, render = session['card'], session['render']
    if stage == 'kms':
        patterns = [flag for flag, enabled in (('--rgb4444', rgb4444), ('--rgb5551', rgb5551),
                                              ('--unorm16', unorm16), ('--indexed', indexed), ('--packed', packed), ('--pan', pan), ('--handoff', handoff),
                                              ('--fenced', fenced), ('--channels', channels),
                                              ('--rgb30', rgb30)) if enabled]
        require(len(patterns) + direct + direct_rgb30 <= 1, 'Each KMS pattern suite needs a separate run')
        display = ('--fenced', render) if fenced else (patterns[0] if patterns else '--exercise',)
        gbm = ('--framebuffers',) if channels else ()
        gate = ('--delayed',) if delayed else ()
        queries = [('vulkan-dmabuf-layouts', render, '--layouts')] if layouts else []
        implicit = [('gbm-share-implicit', card, '7f57535800000001', '--implicit')] if gbm_implicit else []
        deep = [('gbm-share-rgb30', card, '7f57535800000001', '--rgb30')] if gbm_rgb30 else []
        if gbm_implicit_rgb30:
            deep.append(('gbm-share-implicit-rgb30', card, '7f57535800000001', '--implicit-rgb30'))
        option = ('--rgb30',) if direct_rgb30 else ()
        if direct_imported:
            option += ('--imported',)
        if direct_after_exit:
            option += ('--after-exit',)
            if direct_late_import:
                option += ('--late-import',)
        present = [('vulkan-dmabuf-direct', render, '--isolated-inactive-card', card, *option)] if direct or direct_rgb30 else []
        return [('dumb', card), *queries, ('gbm-share', card, '7f57535800000001', *gbm), *implicit, *deep,
                ('vulkan-dmabuf', render, *gate),
                *([('gbm-share-linear', card, '0', *gbm), ('vulkan-dmabuf-linear', render, '--linear', *gate)] if linear else []),
                *present, ('cpu-scanout', '--isolated-inactive-card', card, *display)]
    if stage == 'x11':
        return [('dri3', render), ('vulkan-xcb', render)]
    if stage == 'wayland':
        return [('vulkan-wayland', render)]
    raise ValueError('Unknown stage')


def check_exit(name, result):
    if result.returncode < 0:
        number = -result.returncode
        reason = signal.strsignal(number) or 'unknown signal'
        hint = ' (check the CPU instruction set used for the probe build)' if number == signal.SIGILL else ''
        raise ValueError(f'{name} terminated by signal {number} ({reason}){hint}')
    require(result.returncode == 0, f'{name} exited with status {result.returncode}')
    require('PASS ' in result.stdout, f'{name} did not report a passing check')


def run(args):
    require(not args.firefox or args.stage == 'x11', '--firefox applies to x11 only')
    require(not args.linear or args.stage == 'kms', '--linear applies to kms only')
    require(not args.layouts or args.stage == 'kms', '--layouts applies to kms only')
    require(not args.direct_rgb30 or args.stage == 'kms', '--direct-rgb30 applies to kms only')
    require(not args.direct or args.stage == 'kms', '--direct applies to kms only')
    require(not args.gbm_implicit_rgb30 or args.stage == 'kms', '--gbm-implicit-rgb30 applies to kms only')
    require(not args.gbm_rgb30 or args.stage == 'kms', '--gbm-rgb30 applies to kms only')
    require(not args.gbm_implicit or args.stage == 'kms', '--gbm-implicit applies to kms only')
    require(not args.channels or args.stage == 'kms', '--channels applies to kms only')
    require(not args.rgb30 or args.stage == 'kms', '--rgb30 applies to kms only')
    require(not args.fenced or args.stage == 'kms', '--fenced applies to kms only')
    require(not (args.rgb4444 or args.rgb5551) or args.stage == 'kms', 'RGB16 applies to kms only')
    require(not args.unorm16 or args.stage == 'kms', '--unorm16 applies to kms only')
    require(not args.indexed or args.stage == 'kms', '--indexed applies to kms only')
    require(not args.handoff or args.stage == 'kms', '--handoff applies to kms only')
    require(not args.pan or args.stage == 'kms', '--pan applies to kms only')
    require(not args.packed or args.stage == 'kms', '--packed applies to kms only')
    require(not args.delayed or args.stage == 'kms', '--delayed applies to kms only')
    session = identity()
    env = os.environ.copy()
    if args.stage == 'kms':
        require(args.isolated_inactive_card, 'KMS requires an explicitly isolated inactive card')
        for key in ('DISPLAY', 'XAUTHORITY', 'WAYLAND_DISPLAY'):
            env.pop(key, None)
    elif args.stage == 'wayland':
        name = env.get('WAYLAND_DISPLAY', '')
        root = Path(env['XDG_RUNTIME_DIR'])
        require(not args.isolated_inactive_card and 'WAYLAND_SOCKET' not in env and
                re.fullmatch(r'[A-Za-z0-9_-][A-Za-z0-9_.-]*', name) and root.is_absolute() and
                root.is_dir() and not root.is_symlink() and root.stat().st_uid == os.geteuid() and
                not root.stat().st_mode & 0o077, 'Use a private Wayland runtime directory')
        socket_path = root / name
        socket = socket_path.lstat()
        require(stat.S_ISSOCK(socket.st_mode) and socket.st_uid == os.geteuid(), 'Invalid Wayland socket')
        # File permissions alone cannot prove admission to the active session.
        try:
            fd = os.open(session['render'], os.O_RDWR | os.O_CLOEXEC | os.O_NOFOLLOW)
        except PermissionError as exc:
            raise ValueError('Render node access denied. Launch in the admitted desktop or its user service') from exc
        os.close(fd)
        for key in ('DISPLAY', 'XAUTHORITY', 'WSX_PATTERN_MARKER'):
            env.pop(key, None)
    else:
        require(not args.isolated_inactive_card and re.fullmatch(r':[0-9]+', env.get('DISPLAY', '')),
                'Use an isolated local X server')
    marker = None
    if args.stage != 'wayland':
        require(args.marker_directory and args.marker_directory.is_absolute() and
                args.marker_directory.is_dir(), 'Invalid marker directory')
        marker = args.marker_directory / ('wsx-pattern-' + session['instance'])
        require(not os.path.lexists(marker), 'Existing test marker')
        env['WSX_PATTERN_MARKER'] = str(marker)
    receipt = {**session, 'stage': args.stage, 'probes': []}
    for name, *arguments in plan(args.stage, session, args.linear, args.packed, args.delayed, args.pan,
                                 args.fenced, args.channels, args.layouts, args.direct, args.gbm_implicit, args.rgb30, args.direct_rgb30,
                                 args.gbm_rgb30, args.gbm_implicit_rgb30, args.handoff, args.direct_after_exit, args.indexed, args.unorm16, args.direct_late_import,
                                 args.rgb4444, args.rgb5551, getattr(args, 'direct_imported', False)):
        require(identity() == session, 'Session or device changed')
        program = next((base for base in ('vulkan-dmabuf', 'gbm-share') if name.startswith(base + '-')), name)
        binary = args.bin_dir.resolve(strict=True) / program
        require(binary.is_file() and not binary.is_symlink(), 'Missing or indirect probe ' + name)
        digest = hashlib.sha256(binary.read_bytes()).hexdigest()
        child_env = env.copy()
        if name in ('gbm-share-implicit', 'gbm-share-implicit-rgb30') and env.get('WSX_GBM_SCANOUT'):
            # Match the session's X server only for the implicit allocation probe.
            adapter = Path(env['WSX_GBM_SCANOUT'])
            require(adapter == Path('/run') / ('wsx-gbm-' + uuid.UUID(session['instance']).hex + '.so'),
                    'GBM adapter does not belong to this session')
            info = adapter.lstat()
            require(stat.S_ISREG(info.st_mode) and info.st_uid == 0 and not info.st_mode & 0o022,
                    'Expected the admitted root-owned GBM adapter')
            child_env['LD_PRELOAD'] = str(adapter)
            adapter_hash = hashlib.sha256(adapter.read_bytes()).hexdigest()
            require(receipt.setdefault('gbm_adapter', adapter_hash) == adapter_hash, 'GBM adapter changed')
        if (args.direct or args.direct_rgb30) and name == 'cpu-scanout':
            # Never let a later CPU frame supply the evidence for a GPU image.
            child_env.pop('WSX_PATTERN_MARKER')
        result = subprocess.run([binary, *arguments], env=child_env, stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, text=True, check=False)
        print(result.stdout, end='', file=sys.stderr, flush=True)
        check_exit(name, result)
        receipt['probes'].append(dict(name=name, sha256=digest, status=result.returncode,
                                      lines=result.stdout.splitlines()))
    if args.firefox:
        require(args.firefox.is_absolute() and args.firefox.is_file(), 'Expected absolute Firefox executable')
        suite = Path(__file__).resolve().parents[1] / 'venus-webgpu'
        runner = suite / 'firefox-regression.py'
        page = suite / 'canvas-regression.html'
        def fingerprints():
            return {name: hashlib.sha256(path.read_bytes()).hexdigest()
                    for name, path in [('browser', args.firefox), ('runner', runner), ('page', page)]}
        hashes = fingerprints()
        browser = runpy.run_path(str(runner))
        reports = {}
        for level in ('core', 'compatibility'):
            require(identity() == session and not os.path.lexists(marker), 'Browser session changed')
            reports[level] = browser['run'](str(args.firefox), level)
        require(hashes == fingerprints(), 'Firefox or probe changed during testing')
        receipt['firefox'] = dict(hashes=hashes, reports=reports)
    if args.stage == 'wayland':
        require(os.path.samestat(socket, socket_path.lstat()), 'Wayland display changed')
    require(identity() == session and (marker is None or not os.path.lexists(marker)),
            'Unconfirmed session or marker cleanup')
    print(json.dumps(receipt, separators=(',', ':')))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('stage', choices=('kms', 'x11', 'wayland'))
    parser.add_argument('--isolated-inactive-card', action='store_true')
    parser.add_argument('--linear', action='store_true', help='Also require explicit linear GBM and Vulkan sharing')
    parser.add_argument('--layouts', action='store_true', help='Query opaque and linear DMA-BUF capabilities per format')
    parser.add_argument('--direct-imported', action='store_true', help='Scan out a surviving second-device Vulkan import')
    parser.add_argument('--direct-late-import', action='store_true', help='Receive the DMA-BUF only after producer exit')
    parser.add_argument('--direct-after-exit', action='store_true', help='Wait for the Vulkan producer to exit before modesetting')
    parser.add_argument('--direct-rgb30', action='store_true', help='Present four device-local packed RGB30 images')
    parser.add_argument('--direct', action='store_true', help='Present three exported Vulkan DMA-BUF images directly on KMS')
    parser.add_argument('--gbm-implicit-rgb30', action='store_true', help='Exercise implicit RGB30 GBM scanout allocations')
    parser.add_argument('--gbm-rgb30', action='store_true', help='Check shared RGB30 framebuffers after producer exit')
    parser.add_argument('--gbm-implicit', action='store_true', help='Exercise implicit GBM allocations with the session adapter')
    parser.add_argument('--fenced', action='store_true', help='Verify pending explicit and implicit KMS fences')
    parser.add_argument('--rgb4444', action='store_true', help='Sample four 4444 formats with low X or alpha')
    parser.add_argument('--rgb5551', action='store_true', help='Sample four 5551 formats with low X or alpha')
    parser.add_argument('--unorm16', action='store_true', help='Sample four linear 64 bpp UNORM16 framebuffer formats')
    parser.add_argument('--indexed', action='store_true', help='Check C8 palette-only updates')
    parser.add_argument('--handoff', action='store_true', help='Recover a live framebuffer after the DRM master exits')
    parser.add_argument('--pan', action='store_true', help='Check visible framebuffer panning and bounds')
    parser.add_argument('--packed', action='store_true', help='Sample 15/16/24-bit CPU framebuffer colors')
    parser.add_argument('--channels', action='store_true', help='Check primary format modifiers, GBM and RGB channel order')
    parser.add_argument('--rgb30', action='store_true', help='Check linear 10-bit RGB framebuffer conversion')
    parser.add_argument('--delayed', action='store_true', help='Delay Vulkan producer work before SYNC_FD import')
    parser.add_argument('--firefox', type=Path, help='Test the installed Firefox with two isolated profiles')
    parser.add_argument('--bin-dir', required=True, type=Path)
    parser.add_argument('--marker-directory', type=Path, help='Required for KMS and X11')
    try:
        run(parser.parse_args())
    except (KeyError, ValueError, OSError) as exc:
        parser.error(str(exc))
