# SPDX-License-Identifier: MIT
import hashlib
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest
from unittest.mock import patch

startup = runpy.run_path(str(Path(__file__).resolve().parents[1] /
                            'integration/graphics-kms/check-probe-startup.py'))


def jobs_for(directory):
    def job(distro, names, **options):
        hashes = {name: hashlib.sha256((directory / name).read_bytes()).hexdigest() for name in names}
        return dict(case=dict(distro=distro, probe_sha256=hashes, **options))
    return [job('x11', startup['KMS'], kms_suites=['standard']),
            job('wayland', ['vulkan-wayland'], wayland=True)]


class StartupTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        for name in startup['KMS'] | {'vulkan-wayland'}:
            (self.root / name).write_bytes(name.encode())
        self.jobs = jobs_for(self.root)

    def test_local_selection_excludes_other_registrations_and_kernels(self):
        local = startup['local_jobs']
        kernel = '6.18.58.1-microsoft-standard-WSL2'
        current = dict(case=dict(distro='WSX-Example-2', kernel=kernel))
        other = dict(case=dict(distro='WSX-Example-1', kernel=kernel))
        old = dict(case=dict(distro='WSX-Example-2', kernel='6.18.54.1-microsoft-standard-WSL2'))
        self.assertEqual(local([other, old, current], 'WSX-Example-2', kernel), [current])
        for registration, release in [(None, kernel), ('WSX-Example', kernel),
                                      ('WSX-Example-2', 'linux'), ('WSX-Example-2', 'other-microsoft')]:
            with self.assertRaises(ValueError):
                local([current], registration, release)

    def test_root_rejected_before_loading_probes(self):
        with patch('os.geteuid', return_value=0), patch('subprocess.run') as run:
            with self.assertRaisesRegex(ValueError, 'non-root'):
                startup['check'](self.root, self.jobs)
            run.assert_not_called()

    def test_schedule_selection(self):
        pins = startup['pins']
        self.assertEqual(set(pins(self.jobs, 'wayland')), {'vulkan-wayland'})
        self.assertEqual(set(pins(self.jobs, 'x11')), startup['KMS'])
        with self.assertRaisesRegex(ValueError, 'No scheduled'):
            pins(self.jobs, 'other')
        bad = jobs_for(self.root)
        bad[1]['case']['probe_sha256']['vulkan-wayland'] = 'a' * 64
        with self.assertRaisesRegex(ValueError, 'conflicting'):
            pins(self.jobs + bad, None)
        bad[1]['case']['probe_sha256'] = {'../unexpected': 'a' * 64}
        with self.assertRaisesRegex(ValueError, 'unexpected'):
            pins(bad, None)

    @patch('subprocess.run')
    @patch('os.geteuid', return_value=1000)
    def test_verify_every_file_before_launch(self, uid, run):
        last = self.root / 'vulkan-xcb'
        last.write_bytes(b'changed')
        with self.assertRaisesRegex(ValueError, 'Probe changed'):
            startup['check'](self.root, self.jobs)
        last.unlink()
        last.symlink_to(self.root / 'dumb')
        with self.assertRaisesRegex(ValueError, 'regular probe'):
            startup['check'](self.root, self.jobs)
        run.assert_not_called()

    @patch('os.geteuid', return_value=1000)
    def test_loader_and_file_replacement(self, uid):
        def replace(args, **kwargs):
            name, = args
            self.assertEqual(kwargs['env'], {'LC_ALL': 'C', 'LD_BIND_NOW': '1'})
            self.assertEqual(Path(kwargs['executable']).read_bytes(), name.encode())
            replacement = self.root / 'new'
            replacement.write_bytes(name.encode())
            replacement.replace(self.root / name)
            return subprocess.CompletedProcess(args, 2, b'', f'Usage: {name} device'.encode())
        with patch('subprocess.run', side_effect=replace), self.assertRaisesRegex(ValueError, 'replaced'):
            startup['check'](self.root, self.jobs, 'wayland')
        for code, err in [(127, b'missing symbol'), (-4, b''), (2, b'unexpected error'), (0, b'')]:
            with patch('subprocess.run', return_value=subprocess.CompletedProcess([], code, b'', err)):
                with self.assertRaisesRegex(ValueError, 'startup failed'):
                    startup['check'](self.root, self.jobs, 'wayland')

    @unittest.skipUnless(os.environ.get('WSX_TEST_PROBE_BIN'), 'Needs compiled probes')
    def test_compiled_probes(self):
        directory = Path(os.environ['WSX_TEST_PROBE_BIN'])
        self.assertEqual(set(startup['check'](directory, jobs_for(directory))), startup['KMS'] | {'vulkan-wayland'})
