"""Exercise the desktop retirement contract without starting a system unit."""
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest.mock import Mock, patch
import uuid

monitor = runpy.run_path(str(Path(__file__).parents[1] / 'guest/sectionfs-session.py'))['monitor']


class ControlStream(unittest.TestCase):
    connect = staticmethod(monitor.__globals__['control_stream'])

    def test_legacy_and_unavailable(self):
        with patch('socket.socket') as create:
            self.assertIsNone(self.connect(None))
            create.assert_not_called()
            stream = create.return_value
            stream.connect.side_effect = OSError('unavailable')
            self.assertIsNone(self.connect(49000))
            stream.close.assert_called_once()
            stream.sendall.assert_not_called()

    def test_only_activate_after_private_ack(self):
        for ack in (b'V', b'X', b''):
            with self.subTest(ack=ack), patch('socket.socket') as create, \
                    patch('select.select', return_value=([0], [], [])), \
                    patch('sys.stdout') as out, patch('os.read', return_value=ack):
                stream = create.return_value
                if ack == b'V':
                    self.assertIs(self.connect(49000), stream)
                    stream.setblocking.assert_called_once_with(True)
                else:
                    with self.assertRaisesRegex(RuntimeError, 'Unconfirmed'):
                        self.connect(49000)
                    stream.close.assert_called_once()
                    stream.setblocking.assert_not_called()
                hello = out.buffer.write.call_args.args[0]
                self.assertEqual(hello[:32], b'WSX-SECTIONFS-VSOCK-CONTROL-V1!!')
                self.assertEqual(len(hello), 64)
                stream.sendall.assert_called_once_with(hello[32:])


class SectionFsSession(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.instance = uuid.uuid4()
        self.identity = {'instance': str(self.instance)}
        (self.root / (self.instance.hex + '.json')).touch()
        self.receipt = dict(self.identity, session_retired=True, gpu_retired=False, session_result='stopped')
        self.child = Mock()
        self.child.poll.return_value = None

    def exercise(self, states):
        call = Mock(side_effect=[dict(self.identity, state=s) for s in states] + [self.receipt])
        with patch.dict(monitor.__globals__, RUN=self.root), patch('time.sleep'):
            monitor(self.instance, self.child, self.child, call, self.root)
        call.assert_called_with('session.stop', self.identity)
        self.assertEqual(call.call_count, len(states) + 1)

    def test_input_cancel_needs_stop_and_exact_identity_before_prepare(self):
        (self.root / (self.instance.hex + '.json')).unlink()
        cancel = self.root / 'sectionfs.cancel-before-prepare'
        stop = self.root / 'sectionfs.stop'
        owner = self.root / (self.instance.hex + '.owner.json')
        call = Mock()
        with patch.dict(monitor.__globals__, RUN=self.root), patch('time.sleep'):
            for identity, stopped, owned in [(self.instance, False, False),
                                             (uuid.uuid4(), True, False),
                                             (self.instance, True, True)]:
                cancel.write_text(str(identity))
                if stopped:
                    stop.touch()
                if owned:
                    owner.touch()
                with self.subTest(identity=identity, stopped=stopped, owned=owned), \
                        patch('time.monotonic', side_effect=[0, 151]):
                    with self.assertRaisesRegex(TimeoutError, 'transition timed out'):
                        monitor(self.instance, self.child, self.child, call, self.root)
            owner.unlink()
            with patch('time.monotonic', side_effect=[0, 151]):
                monitor(self.instance, self.child, self.child, call, self.root)
        call.assert_not_called()

    def test_input_cancel_cannot_skip_prepared_session(self):
        (self.root / 'sectionfs.stop').touch()
        (self.root / 'sectionfs.cancel-before-prepare').write_text(str(self.instance))
        self.exercise(['running'])

    def test_logout_after_initial_inactive(self):
        self.exercise(['stopped', 'starting', 'running', 'stopped'])

    def test_windows_stop(self):
        (self.root / 'sectionfs.stop').touch()
        self.exercise(['running'])

    def test_descriptor_lost_while_stopping(self):
        def lose_descriptor(_):
            (self.root / 'sectionfs.cancel-before-prepare').write_text(str(self.instance))
            (self.root / (self.instance.hex + '.json')).unlink(missing_ok=True)
            (self.root / 'sectionfs.stop').touch()

        call = Mock(return_value=dict(self.identity, state='running'))
        with patch.dict(monitor.__globals__, RUN=self.root), \
                patch('time.sleep', side_effect=lose_descriptor), \
                patch('time.monotonic', side_effect=[0, 1, 11]):
            with self.assertRaisesRegex(TimeoutError, 'unavailable during stop'):
                monitor(self.instance, self.child, self.child, call, self.root)
        call.assert_called_once_with('session.status', self.identity)

    def test_unknown_status_timeout(self):
        with patch('time.monotonic', side_effect=[0, 2, 12]):
            with self.assertRaisesRegex(TimeoutError, 'status unavailable'):
                self.exercise(['running', 'unknown', 'unknown'])

    def test_status_recovery_resets_timeout(self):
        with patch('time.monotonic', side_effect=[0, 2, 15]):
            self.exercise(['running', 'unknown', 'running', 'unknown', 'stopped'])

    def test_wrong_instance_or_incomplete_receipt(self):
        for key, value in [('instance', str(uuid.uuid4())), ('session_retired', False), ('gpu_retired', True)]:
            with self.subTest(key=key), patch.dict(self.receipt, {key: value}):
                with self.assertRaisesRegex(RuntimeError, 'Unconfirmed'):
                    self.exercise(['running', 'stopped'])

    def test_live_owner(self):
        (self.root / (self.instance.hex + '.owner.json')).touch()
        with self.assertRaisesRegex(RuntimeError, 'not retired'):
            self.exercise(['running', 'stopped'])

    def test_failed_unit(self):
        with self.assertRaisesRegex(RuntimeError, 'Desktop unit failed'):
            self.exercise(['failed'])

    def test_transport_lost(self):
        self.child.poll.return_value = 1
        with self.assertRaisesRegex(RuntimeError, 'Transport exited'):
            self.exercise([])


class SectionFsAdmission(unittest.TestCase):
    def test_module_dependency_order(self):
        path = Path(__file__).parents[1] / 'guest/module-reuse.py'
        names = [name for name, _ in runpy.run_path(str(path))['SECTIONFS']]
        self.assertEqual(names, ['drm_kms_helper', 'virtio_dma_buf', 'virtio_msg',
                                 'virtio_gpu', 'wsx_sectionfs'])

    def test_failed_drain_requires_complete_removal(self):
        check = runpy.run_path(str(Path(__file__).parents[1] / 'guest/sectionfs-unbound.py'))['removed']
        instance = str(uuid.uuid4())
        for name in ('sys/module/virtio_gpu', 'sys/module/virtio_msg', 'sys/module/virtio_dma_buf',
                     'sys/module/drm_kms_helper', 'sys/module/wsx_sectionfs',
                     'sys/devices/wsx-d1-native', 'mnt/wsl/wsx-other', 'run/wsx/live.json'):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                (root / 'sys/module').mkdir(parents=True)
                self.assertTrue(check(instance, root))
                (root / name).mkdir(parents=True)
                self.assertFalse(check(instance, root))

    def test_recovery_requires_exact_pending_carrier_and_driver_confirmation(self):
        import errno
        import shutil
        tools = runpy.run_path(str(Path(__file__).parents[1] / 'guest/sectionfs-unbound.py'))
        recover = tools['recover_once']
        instance = uuid.uuid4()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            module = root / 'sys/module/wsx_sectionfs'
            params = module / 'parameters'
            params.mkdir(parents=True)
            (params / 'wsx_sectionfs_instance').write_text(instance.hex)
            (params / 'session_mode').write_text('Y')
            carrier = root / 'sys/devices/wsx-d1-native'
            carrier.mkdir(parents=True)
            (root / 'dev').mkdir()
            control = root / 'dev/wsx_d1_drm'
            control.touch()
            with patch('fcntl.ioctl') as ioctl, patch('subprocess.run') as unload:
                self.assertFalse(recover(str(uuid.uuid4()), root))
                for value in (None, 'N', 'Y'):
                    if value:
                        (params / 'parent_pending').write_text(value)
                    with self.assertRaises(tools['RecoveryPending']):
                        recover(str(instance), root)
                ioctl.assert_not_called()
                (carrier / 'module').symlink_to(module)
                ioctl.side_effect = OSError(errno.EBUSY, 'lease')
                with self.assertRaises(tools['RecoveryPending']):
                    recover(str(instance), root)
                self.assertEqual(ioctl.call_args.args[1:], (0x40204405, instance.hex.encode()))
                ioctl.side_effect = None
                with self.assertRaises(tools['RecoveryPending']):
                    recover(str(instance), root)
                unload.assert_not_called()
                ioctl.side_effect = lambda *_: shutil.rmtree(carrier)
                unload.side_effect = lambda *a, **kw: (shutil.rmtree(module), control.unlink())
                self.assertTrue(recover(str(instance), root))
                unload.assert_called_once_with(['/usr/bin/rmmod', 'wsx_sectionfs'], check=True)

    def test_unbound_rejects_retained_state(self):
        path = Path(__file__).parents[1] / 'guest/sectionfs-unbound.py'
        check = runpy.run_path(str(path))['unbound']
        instance = uuid.uuid4()
        for name in ('sys/module/wsx_sectionfs', 'sys/devices/wsx-d1-native',
                     'dev/wsx_d1_drm', 'run/seatd.sock',
                     'mnt/wsl/wsx-' + instance.hex, 'run/wsx/another.json',
                     'sys/bus/platform/devices/wsx-virtio-msg.2.auto'):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                self.assertTrue(check(str(instance), root))
                self.assertFalse(check(str(uuid.UUID(int=0)), root))
                (root / name).mkdir(parents=True)
                self.assertFalse(check(str(instance), root))


class SectionfsIdentity(unittest.TestCase):
    def test_pci_card_requires_exact_carrier_module_and_id(self):
        session = monitor.__globals__
        instance = uuid.uuid4()
        with tempfile.TemporaryDirectory() as temp:
            sys = Path(temp)
            module = sys / 'module/wsx_sectionfs'
            params = module / 'parameters'
            params.mkdir(parents=True)
            (params / 'wsx_sectionfs_instance').write_text(instance.hex)
            (params / 'session_mode').write_text('Y')
            (module / 'initstate').write_text('live')
            carrier = sys / 'devices/wsx-d1-native'
            device = carrier / 'pcifff0:00/fff0:00:00.0'
            device.mkdir(parents=True)
            (carrier / 'module').symlink_to(module)
            bus = sys / 'bus/pci'
            bus.mkdir(parents=True)
            (device / 'subsystem').symlink_to(bus)
            (device / 'vendor').write_text('0x1af4\n')
            (device / 'device').write_text('0x1050\n')
            card = sys / 'class/drm/card1'
            card.mkdir(parents=True)
            (card / 'device').symlink_to(device)
            with patch.dict(session, SYS=sys):
                lookup = session['card_for']
                self.assertEqual(lookup(instance), '/dev/dri/card1')
                with self.assertRaises(RuntimeError):
                    lookup(uuid.uuid4())
                (device / 'device').write_text('0x1043\n')
                with self.assertRaises(RuntimeError):
                    lookup(instance)
                (device / 'device').write_text('0x1050\n')
                (carrier / 'module').unlink()
                (carrier / 'module').symlink_to(bus)
                with self.assertRaises(RuntimeError):
                    lookup(instance)


class ConcurrentSectionFS(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.sys = self.root / 'sys'
        self.module = self.sys / 'module/wsx_sectionfs'
        self.params = self.module / 'parameters'
        self.params.mkdir(parents=True)
        (self.module / 'initstate').write_text('live')
        for flag in ('multi_session', 'session_mode'):
            (self.params / flag).write_text('Y')
        self.records = self.params / 'sessions'
        self.a, self.b = uuid.uuid4(), uuid.uuid4()
        self.records.write_text(f'0 {self.a.hex} active\n1 {self.b.hex} active\n')
        self.session = monitor.__globals__
        self.enterContext(patch.dict(self.session, SYS=self.sys))
        bus = self.sys / 'bus/pci'
        bus.mkdir(parents=True)
        for slot, card in [(0, 'card8'), (1, 'card2')]:
            carrier = self.sys / 'devices' / ('wsx-d1-native.1' if slot else 'wsx-d1-native')
            domain = f'{0xfff0 + slot:04x}'
            device = carrier / f'pci{domain}:00/{domain}:00:00.0'
            device.mkdir(parents=True)
            (carrier / 'module').symlink_to(self.module)
            (device / 'subsystem').symlink_to(bus)
            (device / 'vendor').write_text('0x1af4')
            (device / 'device').write_text('0x1050')
            path = self.sys / 'class/drm' / card
            path.mkdir(parents=True)
            (path / 'device').symlink_to(device)

    def test_stop_one_preserves_peer_and_slot_reuse_is_instance_bound(self):
        lookup = self.session['card_for']
        finish = self.session['finish_session']
        unload = Mock()
        self.assertEqual(lookup(self.a), '/dev/dri/card8')
        self.assertEqual(lookup(self.b), '/dev/dri/card2')
        with self.assertRaises(RuntimeError):
            finish(self.a, True, unload)
        replacement = uuid.uuid4()
        self.records.write_text(f'0 {replacement.hex} active\n1 {self.b.hex} active\n')
        finish(self.a, True, unload)
        unload.assert_not_called()
        with self.assertRaises(RuntimeError):
            lookup(self.a)
        self.assertEqual(lookup(self.b), '/dev/dri/card2')
        self.assertEqual(lookup(replacement), '/dev/dri/card8')

    def test_ambiguous_or_pending_identities_are_rejected(self):
        for entry in (f'0 {self.b.hex} active', f'1 {self.a.hex} active',
                      f'15 {self.b.hex} active', f'1 {self.b.hex} unknown'):
            self.records.write_text(f'0 {self.a.hex} active\n{entry}\n')
            with self.subTest(entry=entry), self.assertRaises(RuntimeError):
                self.session['card_for'](self.a)
        self.records.write_text(f'0 {self.a.hex} pending\n')
        with self.assertRaises(RuntimeError):
            self.session['card_for'](self.a)

    def test_recovery_only_drains_the_disconnected_instance(self):
        recovery = runpy.run_path(str(Path(__file__).parents[1] / 'guest/sectionfs-unbound.py'))
        (self.root / 'dev').mkdir()
        (self.root / 'dev/wsx_d1_drm').touch()
        self.records.write_text(f'0 {self.a.hex} pending\n1 {self.b.hex} active\n')
        with patch('fcntl.ioctl') as ioctl, patch('subprocess.run') as unload:
            with self.assertRaises(recovery['RecoveryPending']):
                recovery['recover_once'](str(self.b), self.root)
            ioctl.assert_not_called()
            ioctl.side_effect = lambda *_: self.records.write_text(f'1 {self.b.hex} active\n')
            self.assertTrue(recovery['recover_once'](str(self.a), self.root))
            self.assertEqual(ioctl.call_args.args[1:], (0x40204405, self.a.hex.encode()))
            unload.assert_not_called()
        self.assertEqual(self.session['card_for'](self.b), '/dev/dri/card2')
