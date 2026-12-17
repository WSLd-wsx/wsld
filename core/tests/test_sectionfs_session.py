"""Exercise the desktop retirement contract without starting a system unit."""
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest.mock import Mock, patch
import uuid

monitor = runpy.run_path(str(Path(__file__).parents[1] / 'guest/sectionfs-session.py'))['monitor']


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

    def test_logout_after_initial_inactive(self):
        self.exercise(['stopped', 'starting', 'running', 'stopped'])

    def test_windows_stop(self):
        (self.root / 'sectionfs.stop').touch()
        self.exercise(['running'])

    def test_descriptor_lost_while_stopping(self):
        def lose_descriptor(_):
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

    def test_unbound_rejects_retained_state(self):
        path = Path(__file__).parents[1] / 'guest/sectionfs-unbound.py'
        check = runpy.run_path(str(path))['unbound']
        instance = uuid.uuid4()
        for name in ('sys/module/wsx_sectionfs', 'dev/wsx_d1_drm', 'run/seatd.sock',
                     'mnt/wsl/wsx-' + instance.hex, 'run/wsx/another.json',
                     'sys/bus/platform/devices/wsx-virtio-msg.2.auto'):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                self.assertTrue(check(str(instance), root))
                self.assertFalse(check(str(uuid.UUID(int=0)), root))
                (root / name).mkdir(parents=True)
                self.assertFalse(check(str(instance), root))
