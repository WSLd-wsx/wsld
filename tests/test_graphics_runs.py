import hashlib
import json
import os
import socket
from copy import deepcopy
import functools
from pathlib import Path
import runpy
import signal
import subprocess
import sys
import tempfile
import unittest
import uuid
from types import SimpleNamespace
from unittest.mock import patch

checks = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/check-graphics-runs.py'))


class GraphicsRunChecks(unittest.TestCase):
    def test_failure_before_prepare_reports_input_error_without_claiming_retirement(self):
        with tempfile.TemporaryDirectory() as root:
            directory = Path(root)
            instance = '{' + str(uuid.uuid4()) + '}'
            for name, data in [('native', dict(instance=instance)), ('wsx-runtime', dict(port=50000)),
                               ('state', dict(phase='failed_retained', detail={'error': 'private details'}))]:
                (directory / (name + '.json')).write_text(json.dumps(data))
            log = directory / f'wsx-native-{instance}.log'
            for event, expected in [('bind/listen', '; input bind/listen failed on port 50001'),
                                    ('bind port=50001 error=10048', '; input bind failed on port 50001 (Winsock 10048)'),
                                    ('listen port=50003 error=10048', '')]:
                log.write_text(f'WSX_NATIVE: SectionFS protocol-v2 session={instance} opaque=true\n'
                               f'WSX_INPUT: Input Hyper-V {event}\n'
                               'WSX_NATIVE: SectionFS retirement unconfirmed private details\n')
                with self.assertRaises(ValueError) as error:
                    checks['inspect'](directory)
                self.assertEqual(str(error.exception), 'No first frame' + expected + '; SectionFS retirement unconfirmed')

    def test_input_attachment_is_ordered_and_bound_to_native_session(self):
        check = checks['check_input_attachment']
        identity = str(uuid.uuid4())
        listen = f'WSX_INPUT: listening port=40001 owner=12 instance={identity}'
        associated = f'WSX_INPUT: associated instance={identity}'
        attached = 'WSX_INPUT: attached hwnd=00000000000C031E'
        retired = '{"created":1}'
        lines = [listen, associated, attached, retired]
        self.assertTrue(check(lines, identity, 12, 40000))
        self.assertFalse(check([retired], identity, 12, 40000))
        for bad in [[listen, attached, associated, retired], lines + [listen],
                    [listen, associated, retired, attached], [listen, associated, attached],
                    [listen, associated, 'WSX_INPUT: attached hwnd=0', retired],
                    [listen, associated + 'a', attached, retired],
                    ['WSX_INPUT: Input Hyper-V bind/listen', retired],
                    ['WSX_INPUT: Input Hyper-V bind port=40001 error=10048', *lines]]:
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                check(bad, identity, 12, 40000)
        for args in [(identity, 12, 40002), (identity, 13, 40000), (str(uuid.uuid4()), 12, 40000)]:
            with self.assertRaises(ValueError):
                check(lines, *args)


    def test_runtime_uses_session_snapshot_and_preserves_exact_bytes(self):
        check = checks['check_runtime']
        native = {'executable': 'C:/test/zero-copy/wsx-native-host.exe'}
        source = dict(directory='C:/test/zero-copy', mode='zero-copy')
        files = {name: dict(bytes=10, sha256='b' * 64)
                 for name in ('wsx-native-host.exe', 'libvirglrenderer-1.dll')}
        raw = json.dumps(dict(kind='wsx-native-runtime', schema_version=1,
                              mode='zero-copy', files=files)) + '\r\n'
        with tempfile.TemporaryDirectory() as root:
            directory = Path(root)
            path = directory / 'component-source.json'
            self.assertIsNone(check(directory, native, 'a'))
            path.write_text(json.dumps(source))
            self.assertIsNone(check(directory, native, 'a'))
            source.update(instance='a', verified_manifest=raw)
            path.write_text(json.dumps(source))
            self.assertEqual(check(directory, native, 'a'), hashlib.sha256(raw.encode()).hexdigest())
            for change in [dict(instance='b'), dict(directory='C:/other'), dict(mode='staging-copy'),
                           dict(verified_manifest=raw.replace('libvirglrenderer-1.dll', 'other.dll'))]:
                path.write_text(json.dumps(dict(source, **change)))
                with self.assertRaises((ValueError, KeyError)):
                    check(directory, native, 'a')

    def test_exhausted_retry_rejects_even_after_normal_retirement(self):
        with tempfile.TemporaryDirectory() as root:
            directory = Path(root)
            check = checks['check_display_retries']
            check(directory)
            with self.assertRaisesRegex(ValueError, 'Invalid native stderr'):
                check(directory, required=True)
            stderr = directory / 'native.stderr'
            stderr.write_bytes(b'WSX_SCANOUT_DEFER: matching_image_unreleased\r\n')
            check(directory)
            with stderr.open('ab') as out:
                out.write(b'WSX_SCANOUT_RETRY: resource=9 exhausted no_source_submit=1\r\n')
            with self.assertRaisesRegex(ValueError, 'retry limit exhausted'):
                check(directory)

    def test_batch_keeps_all_rejections_and_fails_closed(self):
        with tempfile.TemporaryDirectory() as root:
            dirs = [Path(root) / name for name in ('incomplete', 'malformed')]
            for directory in dirs:
                directory.mkdir()
            (dirs[1] / 'native.json').write_text('{')
            script = Path(__file__).resolve().parents[1] / 'scripts/check-graphics-runs.py'
            result = subprocess.run([sys.executable, script, '--require-linear', *dirs],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 1, result.stderr)
            report = json.loads(result.stdout)
            self.assertEqual(report['runs'], [])
            self.assertEqual([r['directory'] for r in report['rejected']], [d.name for d in dirs])

    def test_host_reject_cannot_be_hidden_by_a_later_cpu_frame(self):
        for error in ('op=3 resource=9 native_status=-1000072003', 'resource=9 reason=descriptor_mismatch'):
            with self.assertRaisesRegex(ValueError, 'Host rejected opaque scanout'):
                checks['check_presentation']([f'WSX_OPAQUE_REJECT: {error} no_source_submit=1',
                                              'vkr: WSX_PRESENT_FRAME: resource=13 result=0'])

    def test_exit_needs_completed_native_scanout_from_each_producer(self):
        check = checks['check_retired_frames']
        for deep, formats in [(False, [44, 37, 37]), (True, [58, 64, 64, 58])]:
            log = []
            for i, fmt in enumerate(formats, 1):
                log.extend([f'vkr: WSX_SWAPCHAIN_ACTIVE: context=3 resource={i} width=800 height=600 source_complete=1',
                            f'vkr: WSX_RETIRED_FRAME: resource={i} epoch={i} generation=1 format={fmt} result=0'])
            self.assertFalse(check(log, deep))
            with self.assertRaises(ValueError):
                check(log, deep, late_import=True)
            for i in range(len(log)):
                with self.assertRaises(ValueError):
                    check(log[:i] + log[i+1:], deep)
            for old, new in [('epoch=2', 'epoch=1'), ('generation=1', 'generation=0'), ('resource=2', 'resource=7'),
                             ('result=0', 'result=1'), (f'format={formats[1]}', 'format=97')]:
                bad = log.copy()
                bad[3] = bad[3].replace(old, new)
                with self.assertRaises(ValueError):
                    check(bad, deep)

    def test_native_replay_requires_distinct_completed_selections_and_capture_order(self):
        check = checks['check_retired_frames']
        for deep, formats in [(False, [44, 37, 37]), (True, [58, 64, 64, 58])]:
            for late in (False, True):
                log = []
                for i, fmt in enumerate(formats, 1):
                    # Resource and context IDs can be recycled after a producer exits.
                    identity = f'resource=7 epoch={i} generation=2 format={fmt} context=3'
                    capture = 'release' if late else 'describe'
                    first = 'image' if i <= 2 else 'memory'
                    log.extend(['vkr: WSX_SWAPCHAIN_ACTIVE: context=3 resource=7 width=800 height=600 source_complete=1',
                                f'vkr: WSX_RETIRED_FRAME: {identity} capture={capture} first_free={first} result=0',
                                f'WSX_SCANOUT_DISABLED: {identity} completed={2*i-1} presented=1',
                                f'WSX_SCANOUT_DISABLED: {identity} completed={2*i} presented=1'])
                self.assertTrue(check(log, deep, late))
                for event in ('vkr: WSX_PRESENT_OPEN: resource=8 result=0', log[0],
                              'vkr: WSX_SWAPCHAIN_REBUILD: context=3 queue_idle=1'):
                    with self.assertRaises(ValueError):
                        check(log[:3] + [event] + log[3:], deep, late)
                with self.assertRaises(ValueError):
                    check(log, deep, not late)
                for i in range(len(log)):
                    with self.assertRaises(ValueError):
                        check(log[:i] + log[i+1:], deep, late)
                for i, old, new in [(0, 'context=3', 'context=4'), (1, 'first_free=image', 'first_free=memory'),
                                    (2, 'presented=1', 'presented=0'), (3, 'completed=2', 'completed=1'),
                                    (3, 'context=3', 'context=5'), (3, 'generation=2', 'generation=1'),
                                    (3, 'resource=7', 'resource=9'), (3, 'epoch=1', 'epoch=3'),
                                    (6, 'completed=3', 'completed=1'), (9, 'first_free=memory', 'first_free=image')]:
                    bad = log.copy()
                    bad[i] = bad[i].replace(old, new)
                    with self.assertRaises(ValueError):
                        check(bad, deep, late)

    def test_native_release_queue_requires_matching_present_and_replay(self):
        check = checks['check_release_queues']
        for deep, formats in [(False, (44, 37, 37)), (True, (58, 64, 64, 58))]:
            for exited in (True, False):
                suite = dict(direct_rgb30=deep, direct_after_exit=exited, direct_queue_family=3,
                             direct_multi_queue=True)
                log = []
                for phase, fmt in enumerate(formats):
                    epoch = 1 + phase if exited else 1
                    generation = 1 if exited else 1 + phase
                    identity = f'resource=7 epoch={epoch} generation={generation} format={fmt} context=4'
                    log.append('vkr: WSX_SWAPCHAIN_ACTIVE: context=4 resource=7 width=800 height=600 source_complete=1')
                    if exited:
                        log.append(f'vkr: WSX_RETIRED_FRAME: {identity} result=0')
                    mode = 'retired=1' if exited else 'retired=0 device=9'
                    log.append(f'vkr: WSX_RELEASE_QUEUE: {identity} family=3 index={1-phase%2} {mode}')
                    for i in (1, 2):
                        log.append(f'WSX_SCANOUT_DISABLED: {identity} completed={2*phase+i} presented=1')
                self.assertTrue(check(log, suite))
                if not exited:
                    imported = dict(suite, direct_imported=True)
                    alias = []
                    link = 'vkr: WSX_SCANOUT_IMPORTED_CONTEXT: resource=7 creator=6 importer=4'
                    # Each live phase has activation, release and two disables.
                    for index, line in enumerate(log):
                        if index % 4 in (0, 3):
                            alias.append(link)
                        if line.startswith('WSX_SCANOUT_DISABLED:'):
                            line = line.replace('context=4', 'context=6').replace('epoch=1', 'epoch=9')
                        alias.append(line)
                    self.assertTrue(check(alias, imported))
                    self.assertTrue(check([link, *alias], imported))
                    for i in range(0, len(alias), 6):
                        late = alias.copy()
                        late.insert(i + 2, late.pop(i))
                        with self.assertRaisesRegex(ValueError, 'before queue release'):
                            check(late, imported)
                    with self.assertRaisesRegex(ValueError, 'Unexpected imported scanout'):
                        check([link, *log], suite)
                    for old, new in [('creator=6', 'creator=4'), ('importer=4', 'importer=2'),
                                     ('resource=7', 'resource=8'), ('epoch=9', 'epoch=1'),
                                     ('generation=1', 'generation=20')]:
                        bad = alias.copy()
                        i = 5 if old.startswith(('epoch', 'generation')) else 4
                        bad[i] = bad[i].replace(old, new)
                        with self.assertRaises(ValueError):
                            check(bad, imported)
                    with self.assertRaises(ValueError):
                        check(alias[:4] + alias[5:], imported)
                    with self.assertRaises(ValueError):
                        check(log, imported)
                single = [line.replace('index=1', 'index=0') for line in log]
                self.assertTrue(check(single, dict(suite, direct_multi_queue=False)))
                # Later live images may use the same presenter. Its identity
                # cannot be inferred after a rebuild or a queue switch.
                if not exited:
                    one = dict(suite, direct_multi_queue=False)
                    reused = [line + (' reused=1' if i > 3 and 'RELEASE_QUEUE:' in line else '')
                              for i, line in enumerate(single) if not i or 'SWAPCHAIN_ACTIVE:' not in line]
                    self.assertTrue(check(reused, one))
                    for marker in ('vkr: WSX_SWAPCHAIN_REBUILD: context=4 queue_idle=1',
                                   'vkr: WSX_PRESENT_OPEN: resource=7 result=0', single[0]):
                        with self.assertRaises(ValueError):
                            check(reused[:4] + [marker] + reused[4:], one)
                    for old, new in [('device=9', 'device=10'), ('context=4', 'context=5'),
                                     (' reused=1', ''), ('generation=2', 'generation=1')]:
                        bad = reused.copy()
                        bad[4] = bad[4].replace(old, new)
                        with self.assertRaises(ValueError):
                            check(bad, one)
                flagged = log.copy()
                pos = next(i for i, entry in enumerate(log) if 'RELEASE_QUEUE:' in entry)
                flagged[pos] += ' reused=1'
                with self.assertRaises(ValueError):
                    check(flagged, suite)
                with self.assertRaises(ValueError):
                    check(single, suite)
                with self.assertRaises(ValueError):
                    check(log, dict(suite, direct_multi_queue=False))
                for i in range(len(log)):
                    with self.assertRaises(ValueError):
                        check(log[:i] + log[i+1:], suite)
                for old, new in [('index=1', 'index=0'), ('family=3', 'family=2'),
                                 ('presented=1', 'presented=0'), ('completed=4', 'completed=3'),
                                 ('context=4 family', 'context=3 family'), ('resource=7 epoch', 'resource=9 epoch'),
                                 ('retired=1', 'retired=0') if exited else ('device=9', 'device=8'),
                                 ('epoch=2', 'epoch=1') if exited else ('generation=2', 'generation=1')]:
                    bad = log.copy()
                    index = next(i for i, line in enumerate(bad) if old in line)
                    bad[index] = bad[index].replace(old, new)
                    with self.assertRaises(ValueError, msg=old):
                        check(bad, suite)

    def test_probe_exit_signal_keeps_diagnostic(self):
        check = runpy.run_path(str(Path(__file__).resolve().parents[1] /
                                  'integration/graphics-kms/run-probes.py'))['check_exit']
        with self.assertRaisesRegex(ValueError, 'dumb terminated by signal .*CPU instruction set'):
            check('dumb', subprocess.CompletedProcess([], -signal.SIGILL, 'PASS first case'))
        with self.assertRaisesRegex(ValueError, 'status 3'):
            check('dumb', subprocess.CompletedProcess([], 3, 'PASS first case'))
        with self.assertRaisesRegex(ValueError, 'did not report'):
            check('dumb', subprocess.CompletedProcess([], 0, ''))

    def test_linear_stage_keeps_opaque_and_runs_before_scanout(self):
        plan = runpy.run_path(str(Path(__file__).resolve().parents[1] /
                                  'integration/graphics-kms/run-probes.py'))['plan']
        nodes = dict(card='/dev/dri/card2', render='/dev/dri/renderD130')
        self.assertEqual(plan('wayland', nodes), [('vulkan-wayland', nodes['render'])])
        basic = plan('kms', nodes)
        self.assertEqual(plan('kms', nodes, layouts=True),
                         [basic[0], ('vulkan-dmabuf-layouts', nodes['render'], '--layouts'), *basic[1:]])
        dual = plan('kms', nodes, True)
        delayed = plan('kms', nodes, True, delayed=True)
        self.assertEqual(delayed[2], (*dual[2], '--delayed'))
        self.assertEqual(delayed[4], (*dual[4], '--delayed'))
        self.assertEqual(plan('kms', nodes, pan=True)[-1][-1], '--pan')
        channels = plan('kms', nodes, linear=True, channels=True)
        direct = plan('kms', nodes, direct=True)
        self.assertEqual(direct[-2], ('vulkan-dmabuf-direct', nodes['render'],
                                       '--isolated-inactive-card', nodes['card']))
        self.assertEqual(direct[-1], basic[-1])
        deep = plan('kms', nodes, direct_rgb30=True)
        self.assertEqual(deep[-2], (*direct[-2], '--rgb30'))
        for key, original in [('direct', direct), ('direct_rgb30', deep)]:
            self.assertEqual(plan('kms', nodes, direct_imported=True, **{key: True})[-2],
                             (*original[-2], '--imported'))
            with self.assertRaises(ValueError):
                plan('kms', nodes, direct_imported=True, direct_after_exit=True, **{key: True})
            self.assertEqual(plan('kms', nodes, direct_after_exit=True, **{key: True})[-2],
                             (*original[-2], '--after-exit'))
            self.assertEqual(plan('kms', nodes, direct_after_exit=True, direct_late_import=True, **{key: True})[-2],
                             (*original[-2], '--after-exit', '--late-import'))
            with self.assertRaises(ValueError):
                plan('kms', nodes, direct_late_import=True, **{key: True})
        for stage in ('kms', 'x11', 'wayland'):
            with self.assertRaises(ValueError):
                plan(stage, nodes, direct_after_exit=True)
        with self.assertRaises(ValueError):
            plan('kms', nodes, direct=True, direct_rgb30=True)
        self.assertEqual(plan('kms', nodes, gbm_implicit=True)[2],
                         ('gbm-share-implicit', nodes['card'], '7f57535800000001', '--implicit'))
        self.assertEqual(plan('kms', nodes, gbm_implicit=True, gbm_rgb30=True)[3],
                         ('gbm-share-rgb30', nodes['card'], '7f57535800000001', '--rgb30'))
        self.assertEqual(plan('kms', nodes, gbm_implicit_rgb30=True)[2],
                         ('gbm-share-implicit-rgb30', nodes['card'], '7f57535800000001', '--implicit-rgb30'))
        with self.assertRaises(ValueError):
            plan('kms', nodes, channels=True, direct=True)
        self.assertEqual(channels[-1][-1], '--channels')
        for i in (1, 3):
            self.assertEqual(channels[i], (*dual[i], '--framebuffers'))
        self.assertEqual(plan('kms', nodes, rgb30=True)[-1][-1], '--rgb30')
        for variant in ('rgb4444', 'rgb5551'):
            self.assertEqual(plan('kms', nodes, **{variant: True})[-1][-1], '--' + variant)
        with self.assertRaises(ValueError):
            plan('kms', nodes, rgb4444=True, rgb5551=True)
        self.assertEqual(plan('kms', nodes, unorm16=True)[-1][-1], '--unorm16')
        self.assertEqual(plan('kms', nodes, indexed=True)[-1][-1], '--indexed')
        self.assertEqual(plan('kms', nodes, handoff=True)[-1][-1], '--handoff')
        with self.assertRaises(ValueError):
            plan('kms', nodes, handoff=True, direct=True)
        for incompatible in ('packed', 'fenced', 'pan', 'rgb30', 'handoff', 'indexed', 'unorm16', 'rgb4444', 'rgb5551'):
            with self.assertRaises(ValueError):
                plan('kms', nodes, channels=True, **{incompatible: True})
        with self.assertRaises(ValueError):
            plan('kms', nodes, packed=True, pan=True)
        self.assertEqual(plan('kms', nodes, fenced=True)[-1][-2:], ('--fenced', nodes['render']))
        with self.assertRaises(ValueError):
            plan('kms', nodes, fenced=True, pan=True)
        packed = plan('kms', nodes, True, True)
        self.assertEqual(packed[:-1], dual[:-1])
        self.assertEqual(packed[-1], ('cpu-scanout', '--isolated-inactive-card', nodes['card'], '--packed'))
        self.assertEqual(dual[:3] + dual[-1:], basic)
        self.assertEqual(dual[3:5], [('gbm-share-linear', nodes['card'], '0'),
                                     ('vulkan-dmabuf-linear', nodes['render'], '--linear')])

    @unittest.skipUnless(os.name == 'posix', 'Requires sysfs-style symlinks')
    def test_active_session_cannot_select_another_active_card(self):
        resolve = runpy.run_path(str(Path(__file__).resolve().parents[1] /
                                      'integration/graphics-kms/run-probes.py'))['session_device']
        first, second = uuid.uuid4(), uuid.uuid4()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            registry = root / 'module/wsx_sectionfs/parameters/sessions'
            registry.parent.mkdir(parents=True)
            registry.write_text(f'0 {first.hex} active\n14 {second.hex} active\n')
            for card, session, other, suffix, domain in [
                    ('card8', first, second, '', 'fff0'), ('card2', second, first, '.14', 'fffe')]:
                device = root / 'devices' / ('wsx-d1-native' + suffix) / f'pci{domain}:00' / f'{domain}:00:00.0'
                device.mkdir(parents=True)
                link = root / 'class/drm' / card / 'device'
                link.parent.mkdir(parents=True)
                link.symlink_to(device)
                self.assertEqual(resolve(session, Path(card), root), device)
                with self.assertRaisesRegex(ValueError, 'different session'):
                    resolve(other, Path(card), root)
            for rows in [f'0 {first.hex} pending', f'0 {first.hex} active\n0 {second.hex} active',
                         f'0 {first.hex} active\n1 {first.hex} active', f'15 {first.hex} active']:
                registry.write_text(rows)
                with self.assertRaises(ValueError):
                    resolve(first, Path('card8'), root)

    def test_primary_card_accepts_one_unambiguous_desktop_device(self):
        select = runpy.run_path(str(Path(__file__).resolve().parents[1] /
                                    'integration/graphics-kms/run-probes.py'))['primary_card']
        card = '/dev/dri/card7'
        for name in ('WSX_DRM_CARD', 'WSX_MUTTER_DRM_CARD', 'AQ_DRM_DEVICES', 'KWIN_DRM_DEVICES'):
            self.assertEqual(select({name: card}), Path(card))
            self.assertEqual(select({name: card, 'WSX_DRM_CARD': card}), Path(card))
        for env in ({}, {'AQ_DRM_DEVICES': card + ':/dev/dri/card8'}, {'WSX_DRM_CARD': '/dev/dri/renderD128'},
                    {'WSX_DRM_CARD': card, 'KWIN_DRM_DEVICES': '/dev/dri/card8'}):
            with self.assertRaises(ValueError):
                select(env)

    @unittest.skipUnless(hasattr(os, 'geteuid') and hasattr(socket, 'AF_UNIX'), 'Requires Unix socket ownership')
    def test_wayland_stage_uses_only_the_private_display(self):
        run = runpy.run_path(str(Path(__file__).resolve().parents[1] /
                                 'integration/graphics-kms/run-probes.py'))['run']
        session = dict(card='/dev/dri/card1', render=os.devnull, instance='test')
        with tempfile.TemporaryDirectory() as tmp, socket.socket(socket.AF_UNIX) as sock:
            root = Path(tmp)
            sock.bind(str(root / 'wayland-test'))
            (root / 'vulkan-wayland').write_bytes(b'probe')
            args = SimpleNamespace(stage='wayland', isolated_inactive_card=False, bin_dir=root, firefox=None,
                                   linear=False, layouts=False, direct=False, direct_rgb30=False, direct_after_exit=False, direct_late_import=False, gbm_implicit=False, gbm_rgb30=False, gbm_implicit_rgb30=False, channels=False,
                                   rgb4444=False, rgb5551=False, unorm16=False, indexed=False, handoff=False, fenced=False, pan=False, packed=False, delayed=False, rgb30=False)
            env = dict(XDG_RUNTIME_DIR=tmp, WAYLAND_DISPLAY='wayland-test', DISPLAY=':90',
                       XAUTHORITY='other', WSX_PATTERN_MARKER='unexpected')
            with patch.dict(os.environ, env, clear=True), patch.dict(run.__globals__, identity=lambda: session), \
                    patch('subprocess.run', return_value=subprocess.CompletedProcess([], 0, stdout='PASS fixture')) as launch, \
                    patch('builtins.print'):
                run(args)
                self.assertEqual(launch.call_args.kwargs['env'], dict(XDG_RUNTIME_DIR=tmp, WAYLAND_DISPLAY='wayland-test'))
                with patch('os.open', side_effect=PermissionError()), self.assertRaisesRegex(ValueError, 'admitted'):
                    run(args)
                for change in (dict(WAYLAND_SOCKET='3'), dict(WAYLAND_DISPLAY='../other'),
                               dict(WAYLAND_DISPLAY='vulkan-wayland')):
                    with patch.dict(os.environ, change), self.assertRaises(ValueError):
                        run(args)
                launch.assert_called_once()

    def test_wayland_requires_ordered_feedback_on_the_admitted_gpu(self):
        check = checks['check_wayland']
        lines = ['Wayland peer pid=43 uid=1000',
                 'WSI GPU=Virtio-GPU Venus (fixture) vendor=1af4 device=1050 driver=Mesa fixture']
        for i, size in enumerate(('640x480', '512x384')):
            lines.append(f'WSI swapchain={size} images=3 recreated={i}')
            lines.extend(f'Wayland presented frame={16*i+j}' for j in range(16))
        lines.append('PASS Vulkan Wayland WSI 32 presentation confirmations and resize')
        receipt = dict(instance='session', kernel='test', stage='wayland', card='/dev/dri/card1',
                       render='/dev/dri/renderD129', nodes=['226:1', '226:129'],
                       probes=[dict(name='vulkan-wayland', status=0, sha256='a'*64, lines=lines)])
        ok = check(receipt, 'session', 'test', 'fixture', 1000, {'gnome-shell': 43})
        for uid, pid in ((1001, 43), (1000, 45)):
            with self.assertRaises(ValueError):
                check(receipt, 'session', 'test', 'fixture', uid, {'gnome-shell': pid})
        self.assertEqual(ok['presentations'], 32)
        for change in (dict(stage='x11'), dict(nodes=['226:1', '226:128']), dict(instance='other')):
            with self.assertRaises(ValueError):
                check(dict(receipt, **change), 'session', 'test', 'fixture', 1000)
        with self.assertRaises(ValueError):
            check(receipt, 'session', 'test', 'other', 1000)
        for i in range(len(lines)):
            altered = deepcopy(receipt)
            altered['probes'][0]['lines'][i] = lines[i-1]
            with self.assertRaises(ValueError):
                check(altered, 'session', 'test', 'fixture', 1000)
        case = dict(distro='fixture', desktop='gnome', kernel='test', module='a'*64, module_group='4'*64,
                    guest='b'*64, runtime='e'*64, vendor=1, device=2, wayland=True, min_runs=2)
        a = dict(case, instance='one', wayland=ok)
        b = dict(a, instance='two')
        coverage = checks['coverage']
        self.assertEqual(coverage([a, b], [case]), [])
        strict = dict(case, wayland_readback=True)
        self.assertEqual(coverage([a, b], [strict]), [strict])
        with self.assertRaises(ValueError):
            coverage([], [{k: v for k, v in strict.items() if k != 'wayland'}])
        sampled = deepcopy(receipt)
        records = sampled['probes'][0]['lines']
        palette = 'ffe02040ff20e060ff2040e0ffe0c020ffe020c0ff20c0e0ff303030ff909090ffe0e0e0'
        for frame in range(32):
            records[3 + frame + frame // 16] += ' argb=' + palette
            palette = palette[8:] + palette[:8]
        result = check(sampled, 'session', 'test', 'fixture', 1000)
        self.assertEqual(result['samples'], 288)
        self.assertEqual(result['distinct_patterns'], 9)
        unique = dict(case, wayland_unique_frames=True)
        self.assertEqual(coverage([dict(r, wayland=result) for r in (a, b)], [unique]), [unique])
        with self.assertRaises(ValueError):
            coverage([], [dict(case, wayland_unique_frames=1)])
        with self.assertRaises(ValueError):
            coverage([], [{k: v for k, v in unique.items() if k != 'wayland'}])
        self.assertEqual(coverage([dict(r, wayland=result) for r in (a, b)], [strict]), [])
        for frame in range(32):
            index = 3 + frame + frame // 16
            original = records[index]
            for bad in (original.split(' argb=')[0], original[:-8] + '00000000',
                        original[:-72] + original[-64:] + original[-72:-64]):
                records[index] = bad
                with self.assertRaises(ValueError):
                    check(sampled, 'session', 'test', 'fixture', 1000)
            records[index] = original
        colors = [records[3][-72:][i:i+8] for i in range(0, 72, 8)]
        for frame in range(32):
            index = 3 + frame + frame // 16
            step = (1, 2, 4, 5)[frame // 9]
            pixels = ''.join(colors[(frame + step * i) % 9] for i in range(9))
            records[index] = f'Wayland presented frame={frame} argb32={pixels}'
        distinct = check(sampled, 'session', 'test', 'fixture', 1000)
        self.assertEqual((distinct['distinct_patterns'], distinct['samples']), (32, 288))
        self.assertEqual(coverage([dict(r, wayland=distinct) for r in (a, b)], [unique, strict]), [])
        # Preserve frame labels while replaying stale pixels across the resize.
        for frame in range(9, 32):
            index = 3 + frame + frame // 16
            previous = 3 + frame - 9 + (frame - 9) // 16
            original = records[index]
            records[index] = original[:-72] + records[previous][-72:]
            with self.assertRaises(ValueError):
                check(sampled, 'session', 'test', 'fixture', 1000)
            records[index] = original
        for report in (None, dict(ok, binary='f'*64)):
            self.assertEqual(coverage([a, dict(b, wayland=report)], [case]), [case])
        with self.assertRaises(ValueError):
            coverage([], [dict(case, wayland=1)])

    def test_gpu_suites_cannot_mix_hardware_or_drop_a_readback(self):
        check = functools.partial(checks['check_probes'], gpu='testgpu')
        session = dict(instance='fixture', kernel='test', card='/dev/dri/card3',
                       render='/dev/dri/renderD131', nodes=['226:3', '226:131'])

        def probe(name, *lines):
            return dict(name=name, sha256='a' * 64, status=0, lines=list(lines))

        dma = ['Producer Virtio-GPU Venus (testgpu) driver', 'Consumer Virtio-GPU Venus (testgpu) driver']
        for fmt in (44, 37, 50, 43, 97):
            for w, h in [(257, 129), (1005, 1015)]:
                pitch = w * (8 if fmt == 97 else 4)
                dma.append(f'PASS DMA-BUF format={fmt} {w}x{h} modifier=7f57535800000001 '
                           f'pitch={pitch} sync=fd bytes={pitch*h} after_producer_free=1')
        kms = dict(session, stage='kms', probes=[
            probe('dumb', *['PASS dumb/fb/prime ' + size for size in ('32x32', '257x129', '1920x1080')]),
            probe('gbm-share', 'PASS GBM shared modifier=0x7f57535800000001 stride=1028'),
            probe('vulkan-dmabuf', *dma),
            probe('cpu-scanout', 'KMS pattern=0 frame=0 size=800x600', 'KMS pattern=1 frame=2 size=800x600',
                  'KMS pattern=2 frame=34 size=800x600',
                  'PASS CPU modeset, 2 DIRTYFB, 32 page flips with exclusive FLUSH acknowledgements')])
        x11 = dict(session, stage='x11', probes=[
            probe('dri3', 'DRI3 opened=226:3 expected render=226:131',
                  'PASS DRI3 1.2 pixmap write/read and GBM reimport modifier=7f57535800000001 stride=1028'),
            probe('vulkan-xcb', 'WSI GPU=Virtio-GPU Venus (testgpu) vendor=1af4 device=1050 driver=driver',
                  'WSI swapchain=755x566 images=3 recreated=0', 'WSI pattern=3 XCB samples=9',
                  'WSI pattern=4 XCB samples=9', 'WSI swapchain=656x492 images=3 recreated=1',
                  'WSI pattern=5 XCB samples=9', 'PASS Vulkan XCB WSI 32 presents, resize and 27 verified XCB samples')])
        # Both guest stages agree, but the host selected a different adapter.
        with self.assertRaisesRegex(ValueError, 'Unexpected XCB GPU'):
            check(kms, x11, 'fixture', 'test', gpu='other')
        self.assertEqual(check(kms, x11, 'fixture', 'test')['sync_fds'], 10)
        self.assertFalse(check(kms, x11, 'fixture', 'test')['dri3_replay'])
        base = dict(distro='fixture', desktop='xfce', kernel='test', module='a'*64, module_group='4'*64,
                    guest='b'*64, runtime='e'*64, vendor=1, device=2)
        depths = [dict(base, required_probes=[name]) for name in ('x11-rgb24', 'x11-rgb30')]
        coverage = checks['coverage']
        self.assertEqual(coverage([dict(base, instance='old', probes=check(kms, x11, 'fixture', 'test'))], depths), depths)
        with self.assertRaisesRegex(ValueError, 'separate cases'):
            coverage([], [dict(base, required_probes=['x11-rgb24', 'x11-rgb30'])])
        rows = []
        replay = deepcopy(x11)
        stream = replay['probes'][0]['lines']
        stream.insert(1, '')
        replay['probes'][1]['lines'].insert(1, '')
        for fmt in ('XRGB2101010', 'XBGR2101010', 'XBGR8888', 'XRGB8888'):
            stream[1] = f'DRI3 clients=2 size=257x129 producer_closed=1 retained=33153 rewritten=33153 format={fmt}'
            replay['probes'][1]['lines'][1] = f'WSI XCB format={fmt}'
            result = check(kms, replay, 'fixture', 'test')
            self.assertTrue(result['dri3_replay'])
            self.assertIs(result['gbm_fb_replay'], False)
            self.assertEqual(result['x11_format'], fmt)
            self.assertEqual(result['x11_rgb30'], fmt.endswith('2101010'))
            self.assertEqual(result['x11_rgb24'], fmt.endswith('8888'))
            row = dict(base, probes=result, instance=fmt)
            self.assertEqual(coverage([row], depths), [depths[int(fmt.endswith('8888'))]])
            rows.append(row)
            strict = [dict(base, required_probes=['xcb-frames'])]
            self.assertEqual(coverage([row], strict), strict)
            full = deepcopy(replay)
            records = full['probes'][1]['lines']
            resize = records[5]
            del records[3:]
            colors = [bytes.fromhex(c)[1:] for c in checks['WSI_PALETTE']]
            packed = []
            for rgb in colors:
                r, g, b = rgb[::-1] if fmt.startswith('XBGR') else rgb
                if fmt.endswith('8888'):
                    value = r * 65536 + g * 256 + b
                else:
                    value = sum(round(c * 1023 / 255) << shift for c, shift in zip((r, g, b), (20, 10, 0)))
                packed.append(f'{value:08x}')
            phases = list(range(32))
            for left, right in ((0, 3), (15, 4), (31, 5)):
                phases[left], phases[right] = phases[right], phases[left]
            for frame, phase in enumerate(phases):
                if frame == 16:
                    records.append(resize)
                stride = (1, 2, 4, 5)[phase // 9]
                pixels = ''.join(packed[(phase + stride * i) % 9] for i in range(9))
                records.append(f'WSI XCB frame={frame} pattern={phase} pixels={pixels}')
            records.append('PASS Vulkan XCB WSI 32 presents, resize and 288 verified XCB samples')
            report = check(kms, full, 'fixture', 'test')
            self.assertEqual(report['xcb_samples'], 288)
            self.assertEqual(coverage([dict(row, probes=report)], strict), [])
            for frame in range(32):
                index = 3 + frame + frame // 16
                original = records[index]
                previous = (frame - 1) % 32
                records[index] = original[:-72] + records[3 + previous + previous // 16][-72:]
                with self.assertRaisesRegex(ValueError, 'Incorrect XCB readback'):
                    check(kms, full, 'fixture', 'test')
                records[index] = original
        self.assertEqual(coverage(rows, depths), [])
        repeated = [dict(base, required_probes=['dri3-replay'], min_runs=2)]
        self.assertEqual(coverage(rows, repeated), repeated)
        self.assertEqual(coverage(rows + [dict(rows[0], instance='another')], repeated), [])
        for old, new in [('clients=2', 'clients=1'), ('257x129', '129x257'),
                         ('producer_closed=1', 'producer_closed=0'), ('retained=33153', 'retained=33152'),
                         ('rewritten=33153', 'rewritten=0'), ('stride=1028', 'stride=1024'),
                         ('DRI3 1.2', 'DRI3 1.1'), ('modifier=7f', 'modifier=ff'),
                         ('XRGB8888', 'XBGR8888'), ('XRGB8888', 'XRGB2101010')]:
            bad = deepcopy(replay)
            bad['probes'][0]['lines'] = [line.replace(old, new) for line in stream]
            with self.subTest(field=old), self.assertRaises(ValueError):
                check(kms, bad, 'fixture', 'test')
        for field in ('vendor=1af4', 'device=1050'):
            foreign = deepcopy(x11)
            lines = foreign['probes'][-1]['lines']
            lines[0] = lines[0].replace(field, field[:-4] + 'ffff')
            with self.assertRaises(ValueError):
                check(kms, foreign, 'fixture', 'test')
        caps = [dma[0]]
        for fmt in (44, 37, 50, 43, 97):
            caps += [f'DMA-BUF caps format={fmt} modifier=7f57535800000001 planes=1 import=1 export=1 dedicated=1',
                     f'DMA-BUF caps format={fmt} modifier=0000000000000000 planes=0 import=0 export=0 dedicated=0']
        caps.append('PASS DMA-BUF modifier queries for 5 formats')
        queried = deepcopy(kms)
        queried['probes'].insert(1, probe('vulkan-dmabuf-layouts', *caps))
        profiles = check(queried, x11, 'fixture', 'test')['layout_capabilities']
        self.assertTrue(profiles['opaque']['97']['dedicated_only'])
        self.assertFalse(profiles['linear']['44']['exportable'])
        for i, old, new in [(0, 'testgpu', 'other'), (1, '44', '37'), (2, 'import=0', 'import=1'),
                            (5, 'import=1', 'import=0'), (9, 'planes=1', 'planes=2')]:
            broken = deepcopy(queried)
            broken['probes'][1]['lines'][i] = caps[i].replace(old, new)
            with self.assertRaises(ValueError):
                check(broken, x11, 'fixture', 'test')
        queried['probes'][1]['sha256'] = 'd' * 64
        with self.assertRaises(ValueError):
            check(queried, x11, 'fixture', 'test')
        with self.assertRaises(ValueError):
            check(kms, x11, 'fixture', 'test', require_linear=True)
        both = deepcopy(kms)
        both['probes'][0]['lines'].append('PASS GETFB GETFB2 RMFB CLOSEFB lifetime')
        linear = [row.replace('7f57535800000001', '0000000000000000')
                  .replace('pitch=1028 ', 'pitch=1280 ') for row in dma]
        both['probes'][3:3] = [
            probe('gbm-share-linear', 'PASS GBM shared modifier=0x0000000000000000 stride=1280'),
            probe('vulkan-dmabuf-linear', *linear)]
        report = check(both, x11, 'fixture', 'test', require_linear=True)
        inspected = deepcopy(both)
        inspected['probes'].insert(1, probe('vulkan-dmabuf-layouts', *caps))
        with self.assertRaises(ValueError):
            check(inspected, x11, 'fixture', 'test', True)
        inspected['probes'][1]['lines'] = [
            s.replace('planes=0 import=0 export=0', 'planes=1 import=1 export=1') for s in caps]
        self.assertTrue(check(inspected, x11, 'fixture', 'test', True)['layout_capabilities']['linear']['97']['importable'])
        self.assertTrue(report['fb_lifetime'])
        self.assertFalse(report['dumb_after_exit'])
        isolated = deepcopy(both)
        rows = isolated['probes'][0]['lines']
        rows.extend(f'PASS dumb PRIME bpp={bits} after_exit=1 isolated=1 fb_only=1'
                    for bits in (16, 24, 32))
        self.assertTrue(check(isolated, x11, 'fixture', 'test', True)['dumb_after_exit'])
        self.assertFalse(check(isolated, x11, 'fixture', 'test', True)['dumb_views'])
        views = deepcopy(isolated)
        compact = views['probes'][0]['lines']
        compact[-3:-3] = ['PASS dumb views bpp=8 formats=2 offset=2 siblings=1',
                          'PASS dumb PRIME bpp=8 after_exit=1 isolated=1 fb_only=1',
                          'PASS dumb views bpp=16 formats=10 offset=2 siblings=1']
        self.assertTrue(check(views, x11, 'fixture', 'test', True)['dumb_views'])
        self.assertFalse(check(views, x11, 'fixture', 'test', True)['dumb_wide'])
        wide = deepcopy(views)
        wide_rows = wide['probes'][0]['lines']
        wide_rows[-6] = wide_rows[-6].replace('formats=2', 'formats=3')
        wide_rows.extend(['PASS dumb views bpp=64 formats=4 offset=2 siblings=1',
                          'PASS dumb PRIME bpp=64 after_exit=1 isolated=1 fb_only=1'])
        self.assertTrue(check(wide, x11, 'fixture', 'test', True)['dumb_wide'])
        self.assertFalse(check(wide, x11, 'fixture', 'test', True)['dumb_rgbx'])
        rgbx = deepcopy(wide)
        rgbx_rows = rgbx['probes'][0]['lines']
        rgbx_rows.insert(-3, 'PASS dumb views bpp=32 formats=8 offset=2 siblings=1')
        rgbx_rows.insert(-5, 'PASS dumb views bpp=24 formats=2 offset=2 siblings=1')
        self.assertTrue(check(rgbx, x11, 'fixture', 'test', True)['dumb_rgbx'])
        self.assertFalse(check(rgbx, x11, 'fixture', 'test', True)['dumb_rgb16'])
        expanded = deepcopy(rgbx)
        words = expanded['probes'][0]['lines']
        words[-8] = words[-8].replace('formats=10', 'formats=18')
        self.assertTrue(check(expanded, x11, 'fixture', 'test', True)['dumb_rgb16'])
        self.assertFalse(check(expanded, x11, 'fixture', 'test', True)['dumb_legacy'])
        legacy = deepcopy(expanded)
        legacy_rows = legacy['probes'][0]['lines']
        legacy_rows[4:4] = [f'PASS legacy ADDFB bpp={bits} depth={depth} fourcc=[{fmt}] fb_only=1'
                     for bits, depth, fmt in [(8, 8, 'C8  '), (16, 15, 'XR15'), (16, 16, 'RG16'),
                                              (24, 24, 'RG24'), (32, 24, 'XR24'), (32, 30, 'XR30'), (32, 32, 'AR24')]]
        self.assertTrue(check(legacy, x11, 'fixture', 'test', True)['dumb_legacy'])
        for index in range(4, 11):
            bad = deepcopy(legacy)
            bad['probes'][0]['lines'].pop(index)
            with self.assertRaises(ValueError):
                check(bad, x11, 'fixture', 'test', True)
        words[-8] = words[-8].replace('formats=18', 'formats=17')
        with self.assertRaises(ValueError):
            check(expanded, x11, 'fixture', 'test', True)
        for i in range(-10, 0):
            bad = deepcopy(rgbx)
            bad['probes'][0]['lines'].pop(i)
            with self.assertRaises(ValueError):
                check(bad, x11, 'fixture', 'test', True)
        for i in range(-8, 0):
            bad = deepcopy(wide)
            bad['probes'][0]['lines'].pop(i)
            with self.assertRaises(ValueError):
                check(bad, x11, 'fixture', 'test', True)
        for i in range(-6, 0):
            bad = deepcopy(views)
            bad['probes'][0]['lines'].pop(i)
            with self.assertRaises(ValueError):
                check(bad, x11, 'fixture', 'test', True)
        for old, new in [('bpp=24', 'bpp=32'), ('after_exit=1', 'after_exit=0'),
                         ('isolated=1', 'isolated=0'), ('fb_only=1', 'fb_only=0')]:
            damaged = deepcopy(isolated)
            damaged['probes'][0]['lines'][-2] = rows[-2].replace(old, new)
            with self.assertRaises(ValueError):
                check(damaged, x11, 'fixture', 'test')
        rows.pop()
        with self.assertRaises(ValueError):
            check(isolated, x11, 'fixture', 'test')
        self.assertTrue(report['linear'])
        self.assertEqual(report['image_readbacks'], 20)
        self.assertEqual(report['sync_fds'], 20)
        self.assertFalse(report['delayed'])
        gated = deepcopy(both)
        gate = 'PASS delayed Vulkan write, pending SYNC_FD before import'
        gated['probes'][2]['lines'].insert(2, gate)
        with self.assertRaises(ValueError):
            check(gated, x11, 'fixture', 'test', True)
        rows = gated['probes'][4]['lines']
        rows.insert(2, gate)
        self.assertTrue(check(gated, x11, 'fixture', 'test', True)['delayed'])
        self.assertEqual(check(gated, x11, 'fixture', 'test', True)['delayed_readbacks'], 2)
        self.assertFalse(report['vulkan_after_exit'])
        ipc_images = deepcopy(gated)
        for index in (2, 4):
            image_rows = ipc_images['probes'][index]['lines']
            image_rows[3:] = [line + ' after_exit=1' for line in image_rows[3:]]
        checked = check(ipc_images, x11, 'fixture', 'test', True)
        self.assertTrue(checked['vulkan_after_exit'])
        self.assertEqual(checked['after_exit_readbacks'], 20)
        self.assertEqual(checked['after_exit_bytes'], 2 * (257 * 129 + 1005 * 1015) * 24)
        self.assertEqual(report['after_exit_bytes'], 0)
        self.assertIsNone(checked['ipc_sync_fds'])
        ipc_case = dict(base, required_probes=['vulkan-ipc-sync2'])
        self.assertEqual(coverage([dict(base, instance='old', probes=checked)], [ipc_case]), [ipc_case])
        for api in (1, 2):
            tagged = deepcopy(ipc_images)
            for index in (2, 4):
                tagged_rows = tagged['probes'][index]['lines']
                for i in range(3, len(tagged_rows)):
                    sync = 'fd' if i % 2 else 'signalled'
                    tagged_rows[i] = tagged_rows[i].replace(' after_exit=', f' ipc_submit={api} ipc_sync={sync} after_exit=')
            verified = check(tagged, x11, 'fixture', 'test', True)
            self.assertEqual(verified['ipc_sync_fds'], 10)
            self.assertEqual(verified['ipc_sync2'], api == 2)
            self.assertEqual(coverage([dict(base, instance='tagged', probes=verified)], [ipc_case]),
                             [] if api == 2 else [ipc_case])
            relay_case = dict(base, required_probes=['vulkan-ipc-reexport'])
            self.assertFalse(verified['ipc_reexport'])
            relay = deepcopy(tagged)
            for index in (2, 4):
                relay_rows = relay['probes'][index]['lines']
                for i in range(3, len(relay_rows)):
                    relay_rows[i] = relay_rows[i].replace(' after_exit=', ' ipc_reexport=1 after_exit=')
            relayed = check(relay, x11, 'fixture', 'test', True)
            self.assertEqual(len(relayed['ipc_reexport_formats']), 10)
            self.assertEqual(coverage([dict(base, instance='relay', probes=relayed)], [relay_case]), [])
            repeated_case = dict(base, required_probes=['vulkan-repeated-imports'])
            self.assertEqual(coverage([dict(base, instance='old', probes=relayed)], [repeated_case]), [repeated_case])
            repeated = deepcopy(relay)
            for index in (2, 4):
                samples = repeated['probes'][index]['lines']
                for i in range(3, len(samples)):
                    order = 1 if ' 257x129 ' in samples[i] else 2
                    samples[i] = samples[i].replace(' after_exit=', f' dropped_import={order} after_exit=')
            repeated_result = check(repeated, x11, 'fixture', 'test', True)
            self.assertEqual(coverage([dict(base, instance='new', probes=repeated_result)], [repeated_case]), [])
            for marker in ('', ' dropped_import=1', ' dropped_import=0'):
                bad = deepcopy(repeated)
                last = bad['probes'][4]['lines']
                last[-1] = last[-1].replace(' dropped_import=2', marker)
                with self.assertRaises(ValueError):
                    check(bad, x11, 'fixture', 'test', True)
            advertised = deepcopy(relay)
            queries = deepcopy(inspected['probes'][1])
            advertised['probes'].insert(1, queries)
            for i in range(1, 11):
                queries['lines'][i] += ' reexport=1'
            self.assertTrue(check(advertised, x11, 'fixture', 'test', True)['ipc_reexport'])
            for suffix in (' reexport=0', ''):
                queries['lines'][1] = caps[1] + suffix
                with self.assertRaises(ValueError):
                    check(advertised, x11, 'fixture', 'test', True)
            for suffix in ('', ' ipc_reexport=0', ' ipc_reexport=2'):
                incomplete = deepcopy(relay)
                last = incomplete['probes'][4]['lines']
                last[-1] = last[-1].replace(' ipc_reexport=1', suffix)
                with self.assertRaises(ValueError):
                    check(incomplete, x11, 'fixture', 'test', True)
            for i in (-1, -2):
                relay_rows[i] = relay_rows[i].replace('ipc_reexport=1', 'ipc_reexport=0')
            partial = check(relay, x11, 'fixture', 'test', True)
            self.assertEqual(len(partial['ipc_reexport_formats']), 9)
            self.assertEqual(coverage([dict(base, instance='partial', probes=partial)], [relay_case]), [relay_case])
            original = tagged_rows[-1]
            for bad in (original.replace(f'ipc_submit={api}', f'ipc_submit={3-api}'),
                        original.replace('ipc_sync=signalled', 'ipc_sync=unknown'),
                        original.replace(' after_exit=1', ''), ipc_images['probes'][4]['lines'][-1]):
                tagged_rows[-1] = bad
                with self.assertRaises(ValueError):
                    check(tagged, x11, 'fixture', 'test', True)
        for index in (2, 4):
            image_rows = ipc_images['probes'][index]['lines']
            original = image_rows[-1]
            for suffix in ('', ' after_exit=0', ' after_exit=1 after_exit=1'):
                image_rows[-1] = original.removesuffix(' after_exit=1') + suffix
                with self.assertRaises(ValueError):
                    check(ipc_images, x11, 'fixture', 'test', True)
            image_rows[-1] = original
        rows[2] = 'PASS delayed Vulkan write, already signalled'
        with self.assertRaises(ValueError):
            check(gated, x11, 'fixture', 'test', True)
        self.assertFalse(report['packed'])
        self.assertFalse(report['atomic'])
        atomic = deepcopy(both)
        frames = atomic['probes'][-1]['lines']
        frames.insert(3, 'PASS atomic disable/enable, TEST_ONLY valid/invalid, 8 nonblocking flips, 8 OUT_FENCE, 7 IN_FENCE')
        with self.assertRaises(ValueError):
            check(atomic, x11, 'fixture', 'test', True)
        frames[2] = frames[2].replace('frame=34', 'frame=42')
        self.assertTrue(check(atomic, x11, 'fixture', 'test', True)['atomic'])
        self.assertIsNone(check(atomic, x11, 'fixture', 'test', True)['pending_chains'])
        chains = deepcopy(atomic)
        lines = chains['probes'][-1]['lines']
        lines.insert(4, 'PASS DMA-BUF 4 fence chains, pending=0, 8 ordered flips')
        with self.assertRaises(ValueError):
            check(chains, x11, 'fixture', 'test', True)
        lines[2] = lines[2].replace('frame=42', 'frame=50')
        for n in range(5):
            lines[4] = f'PASS DMA-BUF 4 fence chains, pending={n}, 8 ordered flips'
            self.assertEqual(check(chains, x11, 'fixture', 'test', True)['pending_chains'], n)
        self.assertFalse(check(chains, x11, 'fixture', 'test', True)['pan'])
        self.assertFalse(check(chains, x11, 'fixture', 'test', True)['fenced'])
        self.assertFalse(check(chains, x11, 'fixture', 'test', True)['channels'])
        for layout in ('4444', '5551'):
            words = deepcopy(chains)
            word_frames = words['probes'][-1]['lines']
            word_frames[:3] = [f'KMS rgb{layout} pattern={i} format={order}{layout} offset=1 size=800x600'
                          for i, order in zip((0, 1, 2, 6), ('RGBX', 'BGRX', 'RGBA', 'BGRA'))]
            with self.assertRaises(ValueError):
                check(words, x11, 'fixture', 'test', True)
            words['probes'][0] = deepcopy(rgbx['probes'][0])
            views16 = words['probes'][0]['lines']
            views16[-8] = views16[-8].replace('formats=10', 'formats=18')
            self.assertTrue(check(words, x11, 'fixture', 'test', True)['rgb' + layout])
            word_frames[3] = word_frames[3].replace('BGRA', 'RGBA')
            with self.assertRaises(ValueError):
                check(words, x11, 'fixture', 'test', True)
        wide_kms = deepcopy(chains)
        wide_frames = wide_kms['probes'][-1]['lines']
        wide_frames[:3] = [f'KMS unorm16 pattern={i} format={name} offset=1 size=800x600'
                           for i, name in zip((0, 1, 2, 6), ('XRGB16161616', 'XBGR16161616', 'ABGR16161616', 'ARGB16161616'))]
        with self.assertRaises(ValueError):
            check(wide_kms, x11, 'fixture', 'test', True)
        wide_kms['probes'][0] = deepcopy(wide['probes'][0])
        self.assertTrue(check(wide_kms, x11, 'fixture', 'test', True)['unorm16'])
        for i in range(4):
            altered = deepcopy(wide_kms)
            altered['probes'][-1]['lines'][i] = wide_frames[(i + 1) % 4]
            with self.assertRaises(ValueError):
                check(altered, x11, 'fixture', 'test', True)
        deep = deepcopy(chains)
        deep_frames = deep['probes'][-1]['lines']
        deep_frames[:3] = [f'KMS rgb30 pattern={i} format={name} offset={offset} size=800x600'
                           for i, name, offset in ((0, 'XRGB2101010', 0), (1, 'XBGR2101010', 1),
                                                   (2, 'ABGR2101010', 1), (6, 'ARGB2101010', 1))]
        self.assertTrue(check(deep, x11, 'fixture', 'test', True)['rgb30'])
        for i in range(4):
            altered = deepcopy(deep)
            wrong_format = altered['probes'][-1]['lines']
            wrong_format[i] = wrong_format[i].replace('2101010', '8888')
            with self.assertRaises(ValueError):
                check(altered, x11, 'fixture', 'test', True)
        direct = deepcopy(chains)
        direct['probes'].insert(-1, probe('vulkan-dmabuf-direct', dma[0],
              'KMS direct pattern=0 format=XRGB8888 layout=explicit cpu_uploads=0 size=800x600',
              'KMS direct pattern=1 format=XBGR8888 layout=explicit cpu_uploads=0 size=800x600',
              'KMS direct pattern=2 format=ABGR8888 layout=implicit cpu_uploads=0 size=800x600',
              'PASS direct Vulkan KMS scanout'))
        scanout = check(direct, x11, 'fixture', 'test', True)
        self.assertTrue(scanout['direct'])
        self.assertFalse(scanout['direct_rgb30'])
        packed_gpu = deepcopy(direct)
        outputs = packed_gpu['probes'][-2]['lines']
        outputs[1:-1] = [
            f'KMS direct pattern={i} format={fmt} layout={layout} cpu_uploads=0 size=800x600'
            for i, (fmt, layout) in enumerate((('XRGB2101010', 'explicit'), ('XBGR2101010', 'explicit'),
                                              ('ABGR2101010', 'implicit'), ('ARGB2101010', 'implicit')))]
        deep = check(packed_gpu, x11, 'fixture', 'test', True)
        self.assertTrue(deep['direct_rgb30'])
        self.assertFalse(deep['direct'] or deep['rgb30'])
        for original in (direct, packed_gpu):
            self.assertFalse(check(original, x11, 'fixture', 'test', True)['direct_fb_only'])
            retained = deepcopy(original)
            images = retained['probes'][-2]['lines']
            images[1:-1] = [row.replace(' size=', ' fb_only=1 size=') for row in images[1:-1]]
            self.assertTrue(check(retained, x11, 'fixture', 'test', True)['direct_fb_only'])
            self.assertFalse(check(retained, x11, 'fixture', 'test', True)['direct_recreate'])
            replay = deepcopy(retained)
            rows = replay['probes'][-2]['lines']
            rows[1:-1] = [row.replace(' size=', ' prime_recreate=1 size=') for row in rows[1:-1]]
            self.assertTrue(check(replay, x11, 'fixture', 'test', True)['direct_recreate'])
            self.assertFalse(check(replay, x11, 'fixture', 'test', True)['direct_after_exit'])
            exited = deepcopy(replay)
            exit_frames = exited['probes'][-2]['lines']
            exit_frames[1:-1] = [row.replace(' size=', ' after_exit=1 size=') for row in exit_frames[1:-1]]
            self.assertTrue(check(exited, x11, 'fixture', 'test', True)['direct_after_exit'])
            for old_run in (replay, exited):
                self.assertFalse(check(old_run, x11, 'fixture', 'test', True)['direct_release_orders'])
                ordered = deepcopy(old_run)
                order_lines = ordered['probes'][-2]['lines']
                for i in range(1, len(order_lines) - 1):
                    first = 'memory' if 'layout=implicit' in order_lines[i] else 'image'
                    order_lines[i] = order_lines[i].replace(' size=', f' first_free={first} size=')
                self.assertTrue(check(ordered, x11, 'fixture', 'test', True)['direct_release_orders'])
                self.assertFalse(check(ordered, x11, 'fixture', 'test', True)['direct_multi_queue'])
                queues = deepcopy(ordered)
                queue_lines = queues['probes'][-2]['lines']
                queue_lines[1:-1] = [line for i, frame in enumerate(order_lines[1:-1]) for line in
                                     (f'KMS release phase={i} queues=2 family=3 index={1 - i % 2}', frame)]
                report = check(queues, x11, 'fixture', 'test', True)
                self.assertTrue(report['direct_multi_queue'])
                self.assertEqual(report['direct_queue_family'], 3)
                self.assertEqual(report['direct_live'], old_run is replay)
                if old_run is replay:
                    imported = deepcopy(queues)
                    samples = imported['probes'][-2]['lines']
                    for i in range(2, len(samples) - 1, 2):
                        order = 1 + (i // 2 - 1) % 2
                        samples[i] = samples[i].replace('fb_only=1', 'live_import=1').replace(
                            'first_free=image', f'dropped_import={order}').replace(
                            'first_free=memory', f'dropped_import={order}')
                    result = check(imported, x11, 'fixture', 'test', True)
                    self.assertTrue(result['direct_imported'])
                    self.assertFalse(result['direct_fb_only'] or result['direct_live'])
                    samples[2] = samples[2].replace('dropped_import=1', 'dropped_import=2')
                    with self.assertRaises(ValueError):
                        check(imported, x11, 'fixture', 'test', True)
                self.assertFalse(report['direct_sync2'])
                tagged = deepcopy(queues)
                releases = tagged['probes'][-2]['lines']
                for index in range(1, len(releases) - 1, 2):
                    releases[index] += ' submit=1'
                self.assertFalse(check(tagged, x11, 'fixture', 'test', True)['direct_sync2'])
                for index in (3, 5):
                    releases[index] = releases[index][:-1] + '2'
                self.assertTrue(check(tagged, x11, 'fixture', 'test', True)['direct_sync2'])
                for index in range(1, len(releases) - 1, 2):
                    original = releases[index]
                    for invalid in (original[:-9], original[:-1] + ('1' if index in (3, 5) else '2')):
                        releases[index] = invalid
                        with self.assertRaises(ValueError):
                            check(tagged, x11, 'fixture', 'test', True)
                    releases[index] = original
                single = deepcopy(queues)
                commands = single['probes'][-2]['lines']
                commands[:] = [line.replace('queues=2 family=3', 'queues=1 family=0').replace('index=1', 'index=0')
                               for line in commands]
                result = check(single, x11, 'fixture', 'test', True)
                self.assertFalse(result['direct_multi_queue'])
                self.assertEqual(result['direct_queue_family'], 0)
                for replacement in ('queues=2 family=0 index=0', 'queues=1 family=1 index=0',
                                    'queues=1 family=0 index=1'):
                    invalid = deepcopy(single)
                    invalid['probes'][-2]['lines'][3] = 'KMS release phase=1 ' + replacement
                    with self.assertRaises(ValueError):
                        check(invalid, x11, 'fixture', 'test', True)
                queue_lines[1] = queue_lines[1].replace('index=1', 'index=0')
                with self.assertRaises(ValueError):
                    check(queues, x11, 'fixture', 'test', True)
                queue_lines.pop(1)
                with self.assertRaises(ValueError):
                    check(queues, x11, 'fixture', 'test', True)
                late = deepcopy(ordered)
                late_frames = late['probes'][-2]['lines']
                late_frames[1:-1] = [line.replace(' first_free=', ' late_import=1 first_free=') for line in late_frames[1:-1]]
                if old_run is exited:
                    early_result = check(ordered, x11, 'fixture', 'test', True)
                    late_result = check(late, x11, 'fixture', 'test', True)
                    self.assertTrue(early_result['direct_early_import'] and not early_result['direct_late_import'])
                    self.assertTrue(late_result['direct_late_import'] and not late_result['direct_early_import'])
                    late_frames[1] = order_lines[1]
                with self.assertRaises(ValueError):
                    check(late, x11, 'fixture', 'test', True)
                for i, field in ((1, 'image'), (-2, 'memory')):
                    for replacement in ('', ' first_free=unknown', ' first_free=' + ('memory' if i == 1 else 'image')):
                        bad = deepcopy(ordered)
                        bad['probes'][-2]['lines'][i] = order_lines[i].replace(' first_free=' + field, replacement)
                        with self.assertRaises(ValueError):
                            check(bad, x11, 'fixture', 'test', True)
            for token in (' after_exit=1', ' prime_recreate=1', ' fb_only=1'):
                invalid = deepcopy(exited)
                data = invalid['probes'][-2]['lines']
                data[1] = data[1].replace(token, '')
                with self.assertRaises(ValueError):
                    check(invalid, x11, 'fixture', 'test', True)
            for token in (' prime_recreate=1', ' fb_only=1'):
                invalid = deepcopy(replay)
                data = invalid['probes'][-2]['lines']
                data[1] = data[1].replace(token, '')
                with self.assertRaises(ValueError):
                    check(invalid, x11, 'fixture', 'test', True)
            images[1] = images[1].replace(' fb_only=1', '')
            with self.assertRaises(ValueError):
                check(retained, x11, 'fixture', 'test', True)
        for old, new in [('ARGB2101010', 'XRGB2101010'), ('implicit', 'explicit'), ('cpu_uploads=0', 'cpu_uploads=1')]:
            corrupt = deepcopy(packed_gpu)
            rows = corrupt['probes'][-2]['lines']
            rows[-2] = rows[-2].replace(old, new)
            with self.assertRaises(ValueError):
                check(corrupt, x11, 'fixture', 'test', True)
        self.assertEqual(scanout['binaries'], check(chains, x11, 'fixture', 'test', True)['binaries'])
        for i, old, new in [(0, 'testgpu', 'other'), (1, '800x600', '800x601'), (2, 'XBGR', 'XRGB'),
                            (3, 'implicit', 'explicit'), (3, 'cpu_uploads=0', 'cpu_uploads=1')]:
            altered = deepcopy(direct)
            rows = altered['probes'][-2]['lines']
            rows[i] = rows[i].replace(old, new)
            with self.assertRaises(ValueError):
                check(altered, x11, 'fixture', 'test', True)
        direct['probes'][-2]['sha256'] = '0' * 64
        with self.assertRaises(ValueError):
            check(direct, x11, 'fixture', 'test', True)
        channels = deepcopy(chains)
        frames_rgb = channels['probes'][-1]['lines']
        frames_rgb[:3] = [f'KMS channels pattern={i} format={fmt} offset=1 size=800x600'
                          for i, fmt in enumerate(('XBGR8888', 'ABGR8888', 'BGR888'))]
        formats = ['XRGB8888', 'ARGB8888', 'XBGR8888', 'ABGR8888']
        for i, modifier, reject in [(1, '7f57535800000001', 1), (3, '0000000000000000', 0)]:
            with self.assertRaises(ValueError):
                check(channels, x11, 'fixture', 'test', True)
            channels['probes'][i]['lines'] = [
                f'PASS GBM framebuffer={fmt} modifier=0x{modifier} stride=1280 reject_linear={reject}'
                for fmt in formats]
        rgb = check(channels, x11, 'fixture', 'test', True)
        self.assertTrue(rgb['channels'])
        self.assertEqual(rgb['gbm_formats'], formats)
        implicit = deepcopy(channels)
        implicit['gbm_adapter'] = 'c' * 64
        implicit['probes'].insert(2, probe('gbm-share-implicit', *[
            s.replace('framebuffer=', 'implicit=') for s in channels['probes'][1]['lines']]))
        result = check(implicit, x11, 'fixture', 'test', True)
        self.assertTrue(result['gbm_implicit'])
        self.assertFalse(result['gbm_after_exit'])
        ipc = deepcopy(implicit)
        for entry in ipc['probes']:
            if entry['name'].startswith('gbm-share'):
                entry['lines'] = [line + ' after_exit=1' for line in entry['lines']]
        self.assertTrue(check(ipc, x11, 'fixture', 'test', True)['gbm_after_exit'])
        deep_ipc = deepcopy(ipc)
        deep_ipc['probes'].insert(3, probe('gbm-share-rgb30', *[
            line.replace('8888', '2101010') for line in ipc['probes'][1]['lines']]))
        self.assertTrue(check(deep_ipc, x11, 'fixture', 'test', True)['gbm_rgb30'])
        self.assertFalse(check(deep_ipc, x11, 'fixture', 'test', True)['gbm_implicit_rgb30'])
        combined = deepcopy(deep_ipc)
        combined['probes'].insert(4, probe('gbm-share-implicit-rgb30', *[
            line.replace('framebuffer=', 'implicit=') for line in deep_ipc['probes'][3]['lines']]))
        self.assertTrue(check(combined, x11, 'fixture', 'test', True)['gbm_implicit_rgb30'])
        self.assertFalse(check(combined, x11, 'fixture', 'test', True)['gbm_linear_first'])
        first = deepcopy(combined)
        for entry in first['probes']:
            if entry['name'].startswith('gbm-share'):
                entry['lines'] = [line.replace('reject_linear=1 ', 'reject_linear=1 linear_first=1 ')
                                  for line in entry['lines']]
        self.assertTrue(check(first, x11, 'fixture', 'test', True)['gbm_linear_first'])
        self.assertFalse(check(first, x11, 'fixture', 'test', True)['gbm_linear_plane'])
        planes = deepcopy(first)
        entry = next(p for p in planes['probes'] if p['name'] == 'gbm-share-linear')
        entry['lines'] = [line.replace(' after_exit', ' linear_plane=1 pitch_checked=1 after_exit') for line in entry['lines']]
        self.assertTrue(check(planes, x11, 'fixture', 'test', True)['gbm_linear_plane'])
        self.assertFalse(check(planes, x11, 'fixture', 'test', True)['gbm_fb_replay'])
        replay = deepcopy(planes)
        for group in replay['probes']:
            if group['name'].startswith('gbm-share'):
                group['lines'] = [line.replace(' after_exit', ' fb_replay=1 after_exit')
                                  for line in group['lines']]
        self.assertTrue(check(replay, x11, 'fixture', 'test', True)['gbm_fb_replay'])
        for group in replay['probes']:
            if group['name'].startswith('gbm-share'):
                saved = group['lines'][0]
                group['lines'][0] = saved.replace(' fb_replay=1', '')
                with self.assertRaises(ValueError):
                    check(replay, x11, 'fixture', 'test', True)
                group['lines'][0] = saved
        original = entry['lines'][2]
        entry['lines'][2] = original.replace(' pitch_checked=1', '')
        with self.assertRaises(ValueError):
            check(planes, x11, 'fixture', 'test', True)
        entry['lines'][2] = original.replace(' linear_plane=1', '')
        with self.assertRaises(ValueError):
            check(planes, x11, 'fixture', 'test', True)
        for index in (1, 2, 3, 4):
            bad = deepcopy(first)
            rows = bad['probes'][index]['lines']
            rows[0] = rows[0].replace(' linear_first=1', '')
            with self.assertRaises(ValueError):
                check(bad, x11, 'fixture', 'test', True)
        for old, new in [('implicit=', 'framebuffer='), ('2101010', '8888'), ('after_exit=1', '')]:
            bad = deepcopy(combined)
            rows = bad['probes'][4]['lines']
            rows[0] = rows[0].replace(old, new)
            with self.assertRaises(ValueError):
                check(bad, x11, 'fixture', 'test', True)
        for old, new in [('2101010', '8888'), ('after_exit=1', ''), ('reject_linear=1', 'reject_linear=0')]:
            bad = deepcopy(deep_ipc)
            rows = bad['probes'][3]['lines']
            rows[0] = rows[0].replace(old, new)
            with self.assertRaises(ValueError):
                check(bad, x11, 'fixture', 'test', True)
        for entry in ipc['probes']:
            if entry['name'].startswith('gbm-share'):
                original = entry['lines'][0]
                for suffix in ('', ' after_exit=0', ' after_exit=1 after_exit=1'):
                    entry['lines'][0] = original.removesuffix(' after_exit=1') + suffix
                    with self.assertRaises(ValueError):
                        check(ipc, x11, 'fixture', 'test', True)
                entry['lines'][0] = original
        self.assertEqual(result['gbm_adapter'], 'c' * 64)
        for edit in (lambda r: r.update(gbm_adapter='invalid'),
                     lambda r: r['probes'][2].update(sha256='b' * 64),
                     lambda r: r['probes'][2]['lines'].pop(),
                     lambda r: r['probes'].pop(2)):
            altered = deepcopy(implicit)
            edit(altered)
            with self.assertRaises(ValueError):
                check(altered, x11, 'fixture', 'test', True)
        for index, before, after in [(1, 'reject_linear=1', 'reject_linear=0'), (3, 'stride=1280', 'stride=1027'),
                                     (1, 'ARGB8888', 'ABGR8888'), (-1, 'ABGR8888', 'ARGB8888'),
                                     (-1, 'offset=1', 'offset=0')]:
            corrupt = deepcopy(channels)
            rows = corrupt['probes'][index]['lines']
            rows[1] = rows[1].replace(before, after)
            with self.assertRaises(ValueError):
                check(corrupt, x11, 'fixture', 'test', True)
        gated = deepcopy(chains)
        labels = gated['probes'][-1]['lines']
        labels[1:3] = [f'KMS nonblock pattern={i} input={kind} pending=1 late_write=1 size=800x600'
                       for i, kind in enumerate(('explicit', 'implicit'), 1)]
        self.assertTrue(check(gated, x11, 'fixture', 'test', True)['fenced'])
        for field, value in [('implicit', 'explicit'), ('pending=1', 'pending=0'), ('late_write=1', 'late_write=0')]:
            corrupt = deepcopy(gated)
            corrupt['probes'][-1]['lines'][2] = labels[2].replace(field, value)
            with self.assertRaises(ValueError):
                check(corrupt, x11, 'fixture', 'test', True)
        indexed = deepcopy(chains)
        indexed['probes'][-1]['lines'][:3] = [
            'KMS indexed pattern=0 format=C8 atomic=1 invalid_rejected=1 size=800x600',
            'KMS indexed pattern=1 format=C8 legacy=1 readback=1 size=800x600',
            'KMS indexed pattern=2 format=C8 dirty=1 flip=1 size=800x600']
        indexed['probes'][0] = deepcopy(views['probes'][0])
        with self.assertRaises(ValueError):
            check(indexed, x11, 'fixture', 'test', True)
        indexed['probes'][0]['lines'][-6] = 'PASS dumb views bpp=8 formats=3 offset=2 siblings=1'
        self.assertTrue(check(indexed, x11, 'fixture', 'test', True)['indexed'])
        for i, key in enumerate(('invalid_rejected', 'readback', 'dirty')):
            corrupt = deepcopy(indexed)
            rows = corrupt['probes'][-1]['lines']
            rows[i] = rows[i].replace(key + '=1', key + '=0')
            with self.assertRaises(ValueError):
                check(corrupt, x11, 'fixture', 'test', True)
        indexed['probes'][-1]['lines'][1] = indexed['probes'][-1]['lines'][0]
        with self.assertRaises(ValueError):
            check(indexed, x11, 'fixture', 'test', True)
        handoff = deepcopy(chains)
        handoff_frames = handoff['probes'][-1]['lines']
        handoff_frames[:3] = ['KMS handoff pattern=0 closed_active=1 after_exit=1 size=800x600',
                      'KMS handoff pattern=1 recovered=1 dirty=1 size=800x600',
                      'KMS handoff pattern=2 flipped=1 retired=1 active_rmfb=1 size=800x600']
        self.assertTrue(check(handoff, x11, 'fixture', 'test', True)['handoff'])
        for index, flag in enumerate(('after_exit', 'dirty', 'active_rmfb')):
            corrupt = deepcopy(handoff)
            corrupt['probes'][-1]['lines'][index] = handoff_frames[index].replace(flag + '=1', flag + '=0')
            with self.assertRaises(ValueError):
                check(corrupt, x11, 'fixture', 'test', True)
        handoff_frames[1:3] = labels[1:3]
        with self.assertRaises(ValueError):
            check(handoff, x11, 'fixture', 'test', True)
        pan = deepcopy(chains)
        for origin in ['0,0', '200,151', '201,150', '200,150']:
            pan['probes'][-1]['lines'][0] = f'KMS pan pattern=0 origin={origin} size=800x600'
            if origin == '200,150':
                self.assertTrue(check(pan, x11, 'fixture', 'test', True)['pan'])
            else:
                with self.assertRaises(ValueError):
                    check(pan, x11, 'fixture', 'test', True)
        self.assertFalse(check(pan, x11, 'fixture', 'test', True)['damage'])
        damage = pan['probes'][-1]['lines']
        damage[1:3] = ['KMS pan pattern=1 clips=9 size=800x600', 'KMS pan pattern=2 clips=0 size=800x600']
        self.assertTrue(check(pan, x11, 'fixture', 'test', True)['damage'])
        for index, old, new in [(1, 'clips=9', 'clips=1'), (2, 'clips=0', 'clips=9'), (1, '800', '801')]:
            corrupt = deepcopy(pan)
            corrupt['probes'][-1]['lines'][index] = damage[index].replace(old, new)
            with self.assertRaises(ValueError):
                check(corrupt, x11, 'fixture', 'test', True)
        lines[4] = lines[4].replace('pending=4', 'pending=5')
        with self.assertRaises(ValueError):
            check(chains, x11, 'fixture', 'test', True)
        frames[3] = frames[3].replace('8 OUT_FENCE', '7 OUT_FENCE')
        with self.assertRaises(ValueError):
            check(atomic, x11, 'fixture', 'test', True)
        packed = deepcopy(both)
        frames = packed['probes'][-1]['lines']
        frames[:3] = [f'KMS packed pattern={i} depth={depth} bpp={bpp} size=800x600'
                      for i, (depth, bpp) in enumerate([(15, 16), (16, 16), (24, 24)])]
        self.assertTrue(check(packed, x11, 'fixture', 'test', True)['packed'])
        frames[2] = frames[2].replace('bpp=24', 'bpp=32')
        with self.assertRaises(ValueError):
            check(packed, x11, 'fixture', 'test', True)
        for edit in (lambda p: p[0]['lines'].pop(), lambda p: p.pop(3), lambda p: p.pop(4),
                     lambda p: p[2]['lines'].insert(0, 'DIAGNOSTIC FP16 normal values only'),
                     lambda p: p[4]['lines'].insert(0, 'DIAGNOSTIC FP16 normal values only'),
                     lambda p: p[4].update(sha256='b' * 64),
                     lambda p: p[4].update(lines=dma),
                     lambda p: p[4]['lines'].__setitem__(2, linear[2].replace('pitch=1280', 'pitch=1027')),
                     lambda p: p[4]['lines'].__setitem__(2, linear[2].replace('bytes=132612', 'bytes=165120')),
                     lambda p: p[3]['lines'].__setitem__(0, 'PASS GBM shared modifier=0x0000000000000000 stride=1')):
            changed = deepcopy(both)
            edit(changed['probes'])
            with self.assertRaises(ValueError):
                check(changed, x11, 'fixture', 'test')
        for edit in (lambda k, x: x.update(instance='other'),
                     lambda k, x: k['probes'][0].update(status=False),
                     lambda k, x: k['probes'][2]['lines'].pop(),
                     lambda k, x: k['probes'][2]['lines'].reverse(),
                     lambda k, x: x['probes'][0]['lines'].__setitem__(0, 'DRI3 opened=226:2 expected render=226:131'),
                     lambda k, x: x['probes'][1]['lines'].__setitem__(4, 'WSI swapchain=755x566 images=3 recreated=1')):
            a, b = deepcopy(kms), deepcopy(x11)
            edit(a, b)
            with self.assertRaises(ValueError):
                check(a, b, 'fixture', 'test')

    def test_require_complete_ordered_drain_for_same_session(self):
        check = checks['check_retirement']
        summary = json.dumps({'created': 5, 'retired': 5, 'released': True})
        done = 'WSX_NATIVE: SectionFS retired instance=one guest=closed gpu=drained broker=closed'
        self.assertEqual(check([summary, done], 'one')['retired'], 5)
        with self.assertRaisesRegex(ValueError, 'Failed drain at open-context'):
            check(['SectionFS drain phase=open-context open=2'], 'one')
        for lines in ([summary], [done], [summary, summary, done], [done, summary],
                      [summary, done.replace('one', 'two')],
                      [summary.replace('true', 'false'), done],
                      [summary.replace('5', '6', 1), done],
                      [summary, 'SectionFS drain phase=open-context', done]):
            with self.subTest(lines=lines), self.assertRaises(ValueError):
                check(lines, 'one')

    def test_swapchain_handoff_needs_a_fresh_present(self):
        check = checks['check_presentation']
        log = 'WSX_RENDERER: INFO renderer: vkr: WSX_'
        begin = log + 'PRESENT_OPEN: resource=9 result=0'
        success = log + 'PRESENT_FRAME: resource=9 result=0'
        active = log + 'SWAPCHAIN_ACTIVE: context=3 resource=9 width=800 height=600 source_complete=1'
        next_owner = log + 'SWAPCHAIN_HANDOFF: previous=3 next=7 result=0'
        opened = log + 'PRESENT_OPEN: resource=18 result=0'
        active2 = active.replace('context=3 resource=9', 'context=7 resource=18')
        busy = log + 'PRESENT_DEFER: reason=native_window_in_use before_source_submit=1'
        start = [begin, active, success]
        rebuild = log + 'SWAPCHAIN_REBUILD: context=3 queue_idle=1'
        resized = active.replace('width=800', 'width=1024')
        race = log + 'PRESENT_DEFER: reason=resize_race before_source_submit=1'
        self.assertEqual(check(start + [rebuild, race, resized]), [3, 3])
        self.assertEqual(check(start + [rebuild, resized, next_owner, opened, active2]), [3, 3, 7])
        for sample in (start + [rebuild], start + [rebuild, success], start + [rebuild, active2],
                       start + [rebuild, rebuild, resized], start + [rebuild, next_owner, opened, active2],
                       start + [rebuild.replace('idle=1', 'idle=0'), resized],
                       start + [rebuild.replace('context=3', 'context=7'), resized]):
            with self.subTest(sample=sample), self.assertRaises(ValueError):
                check(sample)
        self.assertEqual(check([begin, success]), [])
        self.assertEqual(check(start + [next_owner, opened, active2]), [3, 7])
        self.assertEqual(check(start + [next_owner, opened, busy, active2]), [3, 7])
        for sample in ([], [begin], [begin, success, opened, busy], start + [next_owner],
                       start + [next_owner, opened, busy, success], start + [next_owner, opened, active],
                       start + [next_owner.replace('result=0', 'result=2'), opened, active2],
                       start + [next_owner.replace('previous=3', 'previous=2'), opened, active2],
                       start + [log + 'PRESENT_REJECT: reason=native_window_in_use attempts=5']):
            with self.subTest(sample=sample), self.assertRaises(ValueError):
                check(sample)

    def test_pixel_samples_are_bound_to_the_session(self):
        check = checks['check_patterns']
        owner = dict(instance='fixture', pid=123, creation_filetime='12345')
        valid = dict(owner, suite='all', passed=True, patterns=list(range(6)), markers=list(range(6)),
                     points_per_pattern=9, observations_per_pattern=2)
        check(valid, owner)
        obscured = dict(valid, passed=False, patterns=[], unavailable=2,
                        unavailable_reasons={'point-not-on-client': 2},
                        samples=[dict(observed=-2), dict(observed=-2)])
        with self.assertRaisesRegex(ValueError, 'all 2 attempts.*obscured'):
            check(obscured, owner)
        obscured['samples'][0]['observed'] = 1
        with self.assertRaisesRegex(ValueError, 'Missing visible KMS or WSI samples$'):
            check(obscured, owner)
        log = ['WSX_RENDERER: INFO vkr: WSX_PRESENT_FRAME: resource=143 result=0']
        samples = [dict(expected=i, observed=i, marker=100+i*20,
                        begin=102+i*20+j*5, end=105+i*20+j*5) for i in range(6) for j in range(2)]
        timed = dict(valid, first_resource=143, first_present=101, samples=samples,
                     observer_sha256='b'*64, qpc_hz=10000000, unavailable=0, mismatches={})
        self.assertEqual(check(timed, owner, lines=log), 'b'*64)
        for change in (dict(first_resource=144), dict(first_present=104), dict(samples=samples[:-1]),
                       dict(samples=[samples[1], samples[0], *samples[2:]]),
                       dict(unavailable=1), dict(mismatches={'0': 1}), dict(observer_sha256='bad')):
            with self.assertRaises(ValueError):
                check(dict(timed, **change), owner, lines=log)
        for change in (dict(marker=101), dict(observed=-1), dict(begin=99), dict(expected=True)):
            altered = deepcopy(timed)
            altered['samples'][1].update(change)
            with self.assertRaises(ValueError):
                check(altered, owner, lines=log)
        with self.assertRaises(ValueError):
            check(valid, owner, rgb30=True)
        phases = [0, 1, 2, 6, 3, 4, 5]
        check(dict(valid, suite='rgb30', patterns=phases, markers=phases), owner, rgb30=True)
        for variant in ('rgb4444', 'rgb5551'):
            check(dict(valid, suite=variant, patterns=phases, markers=phases), owner, word=variant)
            with self.assertRaises(ValueError):
                check(dict(valid, suite='unorm16', patterns=phases, markers=phases), owner, word=variant)
        check(dict(valid, suite='unorm16', patterns=phases, markers=phases), owner, unorm16=True)
        with self.assertRaises(ValueError):
            check(dict(valid, suite='rgb30', patterns=phases, markers=phases), owner, unorm16=True)
        for change in (dict(pid=124), dict(creation_filetime='12346'), dict(suite='kms'),
                       dict(patterns=[0, 1, 2, 3, 4, 4]), dict(patterns=[False, 1, 2, 3, 4, 5]),
                       dict(markers=[0, 1, 2]), dict(passed=False), dict(observations_per_pattern=1)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                check(dict(valid, **change), owner)

    def test_hardware_desktop_and_artifact_coverage(self):
        coverage = checks['coverage']
        case = dict(distro='fixture', desktop='xfce', vendor=1, device=2,
                    kernel='kernel', module='a' * 64, module_group='4' * 64, guest='b' * 64, runtime='e' * 64)
        run = dict(case, instance='one')
        self.assertEqual(coverage([run], [case]), [])
        for key in case:
            value = 3 if key in ('vendor', 'device') else 'c' * 64 if key in ('module', 'module_group', 'guest', 'runtime') else 'other'
            other = dict(case, **{key: value})
            self.assertEqual(coverage([run], [case, other]), [other])
        with self.assertRaises(ValueError):
            coverage([run, run], [case])
        with self.assertRaises(ValueError):
            coverage([run], [{}])

    def test_adapter_identity_validates_both_receipts(self):
        identity = checks['adapter_identity']
        vk = dict(device_uuid=list(range(16)), driver_uuid=[1] * 16, node_mask=1)
        selected = dict(display_path='gpu', vulkan=vk)
        runtime = dict(vk, adapter_device_path='gpu')
        self.assertEqual(identity(selected, runtime), dict(
            device_uuid='000102030405060708090a0b0c0d0e0f', driver_uuid='01' * 16, node_mask=1))
        for change in (dict(device_uuid=[2] * 16), dict(driver_uuid=[3] * 16), dict(node_mask=2),
                       dict(device_uuid=[False] + list(range(1, 16))), dict(driver_uuid=[True] * 16),
                       dict(node_mask=True), dict(node_mask=0), dict(node_mask=1 << 32),
                       dict(device_uuid=[0] * 16), dict(driver_uuid=[1] * 15)):
            with self.subTest(change=change):
                with self.assertRaises(ValueError):
                    identity(selected, dict(runtime, **change))
                with self.assertRaises(ValueError):
                    identity(dict(selected, vulkan=dict(vk, **change)), runtime)
        for change in (dict(device_uuid=[0] * 16), dict(driver_uuid=[256] * 16), dict(node_mask=0)):
            with self.assertRaises(ValueError):
                identity(dict(selected, vulkan=dict(vk, **change)), dict(runtime, **change))

    def test_release_repeats_must_use_matching_driver_and_desktop_packages(self):
        coverage = checks['coverage']
        case = dict(distro='fixture', desktop='xfce', vendor=1, device=2, kernel='kernel',
                    module='a' * 64, module_group='4' * 64, guest='b' * 64, runtime='e' * 64, driver_uuid='c' * 32,
                    components={'mesa': '1', 'xfwm4': '2'}, min_runs=2)
        run = dict(case, instance='a', device_uuid='a' * 32, node_mask=1, components=dict(case['components'], venus='1'))
        del run['min_runs']
        second = dict(run, instance='b')
        self.assertEqual(coverage([run, second], [case]), [])
        pinned = dict(case, device_uuid='a' * 32, node_mask=1)
        self.assertEqual(coverage([run, second], [pinned]), [])
        for change in (dict(device_uuid='b' * 32), dict(node_mask=2)):
            self.assertEqual(coverage([dict(r, **change) for r in (run, second)], [pinned]), [pinned])
        unpinned = {k: v for k, v in case.items() if k not in ('components', 'driver_uuid')}
        for change in [dict(driver_uuid='d' * 32), dict(device_uuid='b' * 32), dict(node_mask=2),
                       dict(components={'mesa': '2'}),
                       dict(probes={'binaries': {'dumb': 'c' * 64}})]:
            different = dict(second, instance='c', **change)
            self.assertEqual(coverage([run, different], [unpinned]), [unpinned])
            self.assertEqual(coverage([run, different, second], [unpinned]), [])
        self.assertEqual(coverage([run], [case]), [case])
        for change in [dict(runtime=None), dict(runtime='f' * 64),
                       dict(driver_uuid='d' * 32), dict(components={'mesa': '1'}),
                       dict(components={'mesa': '2', 'xfwm4': '2'})]:
            self.assertEqual(coverage([run, dict(second, **change)], [case]), [case])
        for change in [dict(runtime=None), dict(driver_uuid='bad'), dict(min_runs=True), dict(min_runs=0),
                       dict(device_uuid='0' * 32), dict(device_uuid='A' * 32), dict(node_mask=True),
                       dict(node_mask=0), dict(node_mask=1 << 32),
                       dict(components={}), dict(components={'mesa': ''}), dict(device=False)]:
            with self.assertRaises(ValueError):
                coverage([run, second], [dict(case, **change)])
        with self.assertRaises(ValueError):
            coverage([run, second], [case, dict(case, min_runs=3)])

    def test_progress_keeps_one_stack_and_one_path_per_suite(self):
        case = dict(distro='fixture', desktop='xfce', vendor=1, device=2, kernel='kernel',
                    module='a' * 64, module_group='4' * 64, guest='b' * 64, runtime='e' * 64,
                    kms_suites=['direct', 'standard'], min_runs=2)

        def run(name, mesa, queue=None):
            return dict(case, instance=name, components={'mesa': mesa},
                        probes=dict(atomic=True, fb_lifetime=True, pending_chains=1,
                                    direct=queue is not None, direct_queue_family=queue))

        rows = [run('a', '26', 1), run('b', '26', 2), run('c', '26'), run('d', '26'),
                run('e', '27', 1), run('f', '27', 1)]
        for order in (rows, rows[::-1]):
            progress = []
            self.assertEqual(checks['coverage'](order, [case], progress), [case])
            self.assertEqual(progress, [{'direct': dict(instances=['a'], remaining=1),
                                         'standard': dict(instances=['c', 'd'], remaining=0)}])
        progress = []
        self.assertEqual(checks['coverage'](rows + [run('g', '26', 2)], [case], progress), [])
        self.assertEqual(progress[0]['direct'], dict(instances=['b', 'g'], remaining=0))

    def test_kms_suites_require_one_stack_and_distinct_sessions(self):
        coverage = checks['coverage']
        base = dict(distro='fixture', desktop='xfce', vendor=1, device=2, kernel='kernel',
                    module='a' * 64, module_group='4' * 64, guest='b' * 64, runtime='e' * 64)
        case = dict(base, kms_suites=['channels', 'direct', 'direct-rgb30', 'fenced', 'handoff', 'packed', 'pan', 'rgb30', 'standard'])
        rows = []
        for suite in case['kms_suites']:
            probe = dict(binaries={'dumb': 'a' * 64}, fb_lifetime=True, atomic=True,
                         linear=True, delayed=True, pending_chains=1)
            if suite != 'standard':
                probe[suite.replace('-', '_')] = True
            rows.append(dict(base, instance=suite, components={'mesa': '1'}, driver_uuid='c' * 32, probes=probe))
        self.assertEqual(coverage(rows, [case]), [])
        with self.assertRaisesRegex(ValueError, 'separate cases'):
            coverage([], [dict(base, required_probes=['direct-early-import', 'direct-late-import'])])
        for release in ('direct-early-import', 'direct-after-exit', 'direct-late-import', 'direct-native-replay'):
            with self.assertRaisesRegex(ValueError, 'separate cases'):
                coverage([], [dict(base, required_probes=sorted([release, 'direct-live']))])
        live = dict(base, required_probes=['direct-live', 'direct-multi-queue'])
        record = deepcopy(rows[1])
        record['probes']['direct_multi_queue'] = True
        self.assertEqual(coverage([record], [live]), [live])
        record['probes']['direct_live'] = True
        self.assertEqual(coverage([record], [live]), [live])
        either = dict(base, required_probes=['direct-live', 'direct-queue-replay'])
        with self.assertRaisesRegex(ValueError, 'separate cases'):
            coverage([], [dict(either, kms_suites=['direct', 'packed'])])
        self.assertEqual(coverage([record], [either]), [either])
        record['probes']['direct_queue_replay'] = True
        self.assertEqual(coverage([record], [either]), [])
        self.assertEqual(coverage([record], [live]), [live])
        record['probes']['direct_native_queue'] = True
        self.assertEqual(coverage([record], [live]), [])
        plane = dict(base, kms_suites=['channels'], required_probes=['gbm-linear-plane'])
        channel = deepcopy(rows[0])
        channel['probes']['gbm_linear_plane'] = True
        self.assertEqual(coverage([channel], [plane]), [plane])
        channel['display_log_checked'] = True
        self.assertEqual(coverage([channel], [plane]), [])
        replay = dict(plane, required_probes=['gbm-fb-replay', 'gbm-linear-plane'])
        self.assertEqual(coverage([channel], [replay]), [replay])
        channel['probes']['gbm_fb_replay'] = True
        self.assertEqual(coverage([channel], [replay]), [])
        for change in (dict(kms_suites=['channels', 'direct']), dict(required_layouts=['opaque'])):
            with self.assertRaises(ValueError):
                coverage([], [dict(plane, **change)])
        twice = dict(case, min_runs=2)
        # Direct and GBM-only options do not exist in the CPU baseline.
        mixed = deepcopy(rows)
        mixed[0]['probes'].update(gbm_fb_replay=True, gbm_linear_first=True)
        mixed[1]['probes'].update(direct_after_exit=True, direct_early_import=True,
                                  direct_late_import=False, direct_multi_queue=True, direct_queue_family=3)
        repeated = [dict(row, instance='again-' + row['instance']) for row in mixed]
        self.assertEqual(coverage(mixed + repeated, [twice]), [])
        for index, delta in [(0, dict(gbm_fb_replay=False)), (1, dict(direct_queue_family=4)),
                             (1, dict(direct_early_import=False, direct_late_import=True))]:
            changed = deepcopy(repeated)
            changed[index]['probes'].update(delta)
            self.assertEqual(coverage(mixed + changed, [twice]), [twice])
            extra = dict(repeated[index], instance='third')
            self.assertEqual(coverage(mixed + changed + [extra], [twice]), [])
        more = [dict(row, instance='repeat-' + row['instance']) for row in rows]
        self.assertEqual(coverage(rows + more, [twice]), [])
        for i in range(len(rows)):
            part = rows[:i] + rows[i+1:]
            self.assertEqual(coverage(part, [case]), [case])
            self.assertEqual(coverage(part + more, [twice]), [twice])
        for change in (dict(driver="other"), dict(linear=False), dict(atomic=False), dict(delayed=False), dict(pending_chains=None),
                       dict(binaries={'dumb': 'b' * 64})):
            altered = deepcopy(rows)
            altered[0]['probes'].update(change)
            self.assertEqual(coverage(altered, [case]), [case])
        self.assertEqual(coverage(rows, [dict(base, min_runs=2)]), [dict(base, min_runs=2)])
        for invalid in ([], None, ['pan', 'pan'], ['pan', 'channels'], ['unknown'], 'packed'):
            with self.assertRaises(ValueError):
                coverage([], [dict(base, kms_suites=invalid)])

    def test_required_layouts_are_specific_to_each_adapter(self):
        coverage = checks['coverage']
        base = dict(distro='fixture', desktop='xfce', kernel='kernel', module='a' * 64,
                    module_group='4' * 64, guest='b' * 64, runtime='e' * 64)
        discrete = dict(base, vendor=1, device=2, required_layouts=['opaque'])
        integrated = dict(base, vendor=3, device=4, required_layouts=['opaque', 'linear'])
        a = dict(base, vendor=1, device=2, instance='a', probes={'linear': False})
        b = dict(base, vendor=3, device=4, instance='b', probes={'linear': True}, display_log_checked=True)
        self.assertEqual(coverage([a, b], [discrete, integrated]), [])
        self.assertEqual(coverage([a, dict(b, display_log_checked=False)], [discrete, integrated]), [integrated])
        self.assertEqual(coverage([a, dict(b, probes={'linear': False, 'layout_capabilities': {'linear': {}}})],
                                  [discrete, integrated]), [integrated])
        self.assertEqual(coverage([dict(a, probes=None), b], [discrete, integrated]), [discrete])
        for invalid in (None, [], ['linear'], 'opaque', ['opaque', 'opaque']):
            with self.assertRaises(ValueError):
                coverage([], [dict(discrete, required_layouts=invalid)])

    def test_probe_requirements_apply_to_every_repetition_on_one_adapter(self):
        coverage = checks['coverage']
        base = dict(distro='fixture', desktop='xfce', kernel='kernel', module='a' * 64,
                    module_group='4' * 64, guest='b' * 64, runtime='e' * 64, vendor=1, device=2)
        other = dict(base, device=3)
        case = dict(base, required_probes=['atomic', 'clean-patterns', 'delayed', 'dumb-after-exit', 'firefox', 'gbm-after-exit', 'gbm-implicit', 'gbm-implicit-rgb30', 'gbm-rgb30', 'layouts', 'pending', 'vulkan-after-exit'],
                    min_runs=2)
        probes = dict(atomic=True, clean_patterns=True, delayed=True, dumb_after_exit=True, firefox={'browser': 'hash'}, gbm_after_exit=True, gbm_implicit=True, gbm_rgb30=True, gbm_implicit_rgb30=True, vulkan_after_exit=True,
                      layout_capabilities={'opaque': True}, pending_chains=4)
        rows = [dict(other, instance='c', probes=None), dict(base, instance='a', probes=probes)]
        second = dict(base, instance='b', probes=probes)
        self.assertEqual(coverage(rows + [second], [case, other]), [])
        for key in probes:
            altered = dict(second, probes=dict(probes, **{key: 0}))
            self.assertEqual(coverage(rows + [altered], [case, other]), [case])
        for bad in (None, [], 'atomic', ['atomic', 'atomic'], ['layouts', 'atomic'], ['direct'], [{}]):
            with self.assertRaises(ValueError):
                coverage([], [dict(base, required_probes=bad)])

    def test_desktop_processes_are_bound_to_admission_and_matrix(self):
        access = dict(instance='session', uid=1000, nodes=['/dev/dri/card1', '/dev/dri/renderD129'])
        receipt = dict(instance='session', uid=1000, kernel='kernel', card=access['nodes'][0],
                       render=access['nodes'][1], elapsed_ns=3000000000,
                       processes={'xfwm4': 123, 'xfce4-session': 456})
        check = checks['check_desktop']
        names = check(receipt, access, 'session', 'kernel')
        self.assertEqual(names, ['xfce4-session', 'xfwm4'])
        for change in [dict(uid=0), dict(uid=2000), dict(instance='other'), dict(kernel='old'),
                       dict(card='/dev/dri/card0'), dict(render='/dev/dri/renderD128'),
                       dict(processes={'one': 1, 'two': 1}), dict(processes={'one': True}),
                       dict(processes={}), dict(elapsed_ns=2999999999)]:
            with self.assertRaises(ValueError):
                check(dict(receipt, **change), access, 'session', 'kernel')
        coverage = checks['coverage']
        case = dict(distro='fixture', desktop='xfce', vendor=1, device=2, kernel='kernel',
                    module='a' * 64, module_group='4' * 64, guest='b' * 64, runtime='e' * 64)
        required = dict(case, desktop_processes=names)
        run = dict(case, instance='one')
        observed = dict(required, instance='two')
        self.assertEqual(coverage([run], [required]), [required])
        self.assertEqual(coverage([observed], [required]), [])
        repeated = dict(case, min_runs=2)
        self.assertEqual(coverage([run, observed], [repeated]), [repeated])
        for invalid in [[], names[::-1], ['x', 'x'], ['../x'], 'xfce']:
            with self.assertRaises(ValueError):
                coverage([], [dict(case, desktop_processes=invalid)])

    def test_desktop_coverage_needs_a_passing_witness_on_the_probe_stack(self):
        gaps = checks['desktop_gaps']
        base = dict(distro='fixture', desktop='xfce', vendor=1, device=2, kernel='kernel',
                    module='a' * 64, module_group='4' * 64, guest='b' * 64, runtime='e' * 64)
        hashes = {'run-probes.py': '1' * 64, 'desktop-processes.py': '2' * 64}
        desktop = dict(base, desktop_processes=['xfce4-session', 'xfwm4'], observer_sha256=hashes)
        probe = dict(base, required_probes=['atomic'])
        session = dict(base, instance='kms', driver_uuid='c' * 32, components={'mesa': '26'},
                       probes={'atomic': True})
        login = dict(desktop, instance='login', driver_uuid='c' * 32, components={'mesa': '26'})
        self.assertEqual(gaps([session, login], [probe]), [probe])
        self.assertEqual(gaps([session, login], [probe, desktop]), [])
        for change in (dict(driver_uuid='d' * 32), dict(device_uuid='b' * 32), dict(node_mask=2),
                       dict(components={'mesa': '27'}),
                       dict(launcher_sha256='f' * 64)):
            runs = [session, dict(login, **change)]
            self.assertEqual(checks['coverage'](runs, [probe, desktop]), [])
            self.assertEqual(gaps(runs, [probe, desktop]), [probe])
        for change in (dict(guest='e' * 64), dict(observer_sha256={}), dict(desktop_processes=None)):
            self.assertEqual(gaps([session, dict(login, **change)], [probe, desktop]), [probe, desktop])
        twice = dict(desktop, min_runs=2)
        progress = []
        self.assertEqual(gaps([session, login], [probe, twice], progress), [probe, twice])
        self.assertEqual(progress, [dict(session=dict(instances=[], remaining=n)) for n in (1, 2)])
        self.assertEqual(gaps([session, login, dict(login, instance='again')], [probe, twice]), [])
        with self.assertRaises(ValueError):
            gaps([session], [])
        del desktop['observer_sha256']
        with self.assertRaises(ValueError):
            gaps([session, login], [probe, desktop])

    @unittest.skipUnless(sys.platform == 'linux', 'Linux process identity')
    def test_desktop_pid_exit_and_foreign_session(self):
        import os
        from unittest.mock import patch
        path = Path(__file__).resolve().parents[1] / 'integration/graphics-kms/desktop-processes.py'
        observe = runpy.run_path(str(path))['observe']
        env = dict(os.environ, WSX_DESKTOP_INSTANCE='fixture')
        with patch.dict(observe.__globals__, identity=lambda: dict(
                instance='fixture', observer_sha256={'run-probes.py': 'a' * 64})):
            command = [sys.executable, '-c', 'import sys; print("ready", flush=True); sys.stdin.read()']
            with subprocess.Popen(command, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as child:
                try:
                    self.assertEqual(child.stdout.readline(), b'ready\n')
                    result = observe([child.pid])
                    self.assertEqual(result['observer_sha256'], {'run-probes.py': 'a' * 64,
                                     'desktop-processes.py': hashlib.sha256(path.read_bytes()).hexdigest()})
                    self.assertEqual(result['processes'], {Path(sys.executable).resolve().name: child.pid})
                    with patch.dict(observe.__globals__, identity=lambda: dict(instance='other')):
                        with self.assertRaisesRegex(ValueError, 'Wrong desktop instance'):
                            observe([child.pid])
                finally:
                    child.stdin.close()
            with subprocess.Popen(command, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as child:
                self.assertEqual(child.stdout.readline(), b'ready\n')
                sample = observe.__globals__['sample']

                def exit_after_snapshot(*args):
                    name = sample(*args)
                    child.stdin.close()
                    return name

                with patch.dict(observe.__globals__, sample=exit_after_snapshot):
                    with self.assertRaisesRegex(ValueError, 'Desktop process exited'):
                        observe([child.pid])
