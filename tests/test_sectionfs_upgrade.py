"""Exercise upgrade handling without accessing the running kernel."""
import importlib.util
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch

SCRIPT = Path(__file__).resolve().parents[1] / 'core/guest/module-reuse.py'


class UpgradeTests(unittest.TestCase):
    def setUp(self):
        spec = importlib.util.spec_from_file_location('upgrade', SCRIPT)
        self.reuse = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.reuse)
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        self.reuse.SYS = root / 'sys'
        self.reuse.PROC = root / 'proc'
        self.reuse.RUN = root / 'run'
        self.reuse.PROC.mkdir()
        self.reuse.RUN.mkdir()
        (self.reuse.PROC / 'kallsyms').write_text('0 t wsx_lookup [virtio_msg]\n')
        self.driver = self.reuse.SYS / 'bus/virtio/drivers/virtio_gpu'
        self.driver.mkdir(parents=True)
        self.modules = self.reuse.SYS / 'module'
        self.order = ['virtio_gpu', 'virtio_msg', 'virtio_dma_buf', 'drm_kms_helper']
        for name in self.order:
            path = self.modules / name
            (path / 'holders').mkdir(parents=True)
            (path / 'notes').mkdir()
            (path / 'notes/.note.gnu.build-id').write_bytes(bytes(16) + b'old')
            (path / 'initstate').write_text('live')
            (path / 'taint').write_text('O')
            (path / 'refcnt').write_text('0' if name == 'virtio_gpu' else '1')
            if name != 'virtio_gpu':
                (path / 'holders/virtio_gpu').touch()
        self.calls = []
        self.conflict = dict(module='drm_kms_helper', loaded=b'old'.hex())

    def remove(self, args, **kwargs):
        self.assertEqual(args, ['/usr/bin/rmmod', self.order[len(self.calls)]])
        self.assertTrue(kwargs['check'])
        self.calls.append(args[1])
        shutil.rmtree(self.modules / args[1])
        if args[1] == 'virtio_gpu':
            for path in self.modules.iterdir():
                (path / 'holders/virtio_gpu').unlink()
                (path / 'refcnt').write_text('0')

    def retire(self, callback=None):
        with patch.object(self.reuse.os, 'access', return_value=True), \
                patch.object(self.reuse.subprocess, 'run', side_effect=callback or self.remove):
            self.reuse.retire_idle_sectionfs(self.conflict)

    def test_reverse_dependency_order(self):
        self.retire()
        self.assertEqual(self.calls, self.order)

    def test_busy_or_unknown_stack(self):
        for path, value in [('virtio_gpu/refcnt', '1'), ('virtio_msg/taint', ''),
                            ('drm_kms_helper/refcnt', '2'), ('virtio_dma_buf/initstate', 'going')]:
            target = self.modules / path
            original = target.read_text()
            target.write_text(value)
            with self.assertRaises(RuntimeError):
                self.retire()
            target.write_text(original)
        for target in [self.modules / 'wsx_sectionfs', self.modules / 'virtio_msg_vsock',
                       self.modules / 'virtio_msg/holders/peer', self.driver / 'virtio0',
                       self.reuse.RUN / 'seatd.sock']:
            target.symlink_to(self.modules)
            with self.assertRaises(RuntimeError):
                self.retire()
            target.unlink()
        (self.reuse.PROC / 'kallsyms').write_text('0 t wsx_lookup [other]\n')
        with self.assertRaises(RuntimeError):
            self.retire()
        self.assertFalse(self.calls)

    def test_unverified_descriptor_blocks_upgrade(self):
        (self.reuse.RUN / 'wsx').mkdir()
        (self.reuse.RUN / 'wsx/unknown.json').write_text('{}')
        with self.assertRaisesRegex(RuntimeError, 'retirement'):
            self.retire()
        self.assertFalse(self.calls)

    def test_changed_identity(self):
        self.conflict['loaded'] = 'abcd'
        with self.assertRaises(RuntimeError):
            self.retire()
        self.assertFalse(self.calls)

    def test_new_reference_stops_removal(self):
        def race(*args, **kwargs):
            self.remove(*args, **kwargs)
            (self.modules / 'drm_kms_helper/refcnt').write_text('1')
        with self.assertRaises(RuntimeError):
            self.retire(race)
        self.assertEqual(self.calls, ['virtio_gpu'])

    def test_kernel_refusal_stops_removal(self):
        def busy(args, **kwargs):
            self.calls.append(args[1])
            raise subprocess.CalledProcessError(1, args)
        with self.assertRaises(subprocess.CalledProcessError):
            self.retire(busy)
        self.assertEqual(self.calls, ['virtio_gpu'])

    def test_shared_provider_blocks_upgrade_until_last_session_exits(self):
        provider = self.modules / 'wsx_sectionfs'
        for directory in ('holders', 'notes', 'parameters'):
            (provider / directory).mkdir(parents=True)
        (provider / 'notes/.note.gnu.build-id').write_bytes(bytes(16) + b'old')
        (provider / 'initstate').write_text('live')
        (provider / 'taint').write_text('O')
        (provider / 'refcnt').write_text('0')
        (provider / 'parameters/multi_session').write_text('Y')
        sessions = provider / 'parameters/sessions'
        holder = self.modules / 'virtio_msg/holders/wsx_sectionfs'
        holder.touch()
        (self.modules / 'virtio_msg/refcnt').write_text('2')
        self.order.insert(0, 'wsx_sectionfs')
        for state in ('active', 'pending'):
            sessions.write_text('1 ' + 'a' * 32 + ' ' + state)
            with self.assertRaises(RuntimeError):
                self.retire()
            self.assertEqual(self.calls, [])
        sessions.write_text('')

        def remove(args, **kwargs):
            self.remove(args, **kwargs)
            if args[1] == 'wsx_sectionfs':
                holder.unlink()
                (self.modules / 'virtio_msg/refcnt').write_text('1')
        self.retire(remove)
        self.assertEqual(self.calls, self.order)
