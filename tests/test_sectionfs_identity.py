# SPDX-License-Identifier: GPL-2.0
"""Compile the provider against an offline PCI fixture."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest


class IdentityTests(unittest.TestCase):
    def test_interleaved_bridge_release(self):
        cc = shlex.split(os.environ.get('HOSTCC', 'cc'))
        if not shutil.which(cc[0]):
            self.skipTest('Requires a host C compiler')
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / 'linux').mkdir()
            for name in ('pci.h', 'virtio_ids.h', 'completion.h'):
                (root / 'linux' / name).touch()
            binary = root / 'identity'
            source = Path(__file__).with_name('sectionfs-identity.c')
            subprocess.run([*cc, '-std=c11', '-Wall', '-Werror', '-I', root,
                            source, '-o', binary], check=True)
            subprocess.run([binary], check=True)
