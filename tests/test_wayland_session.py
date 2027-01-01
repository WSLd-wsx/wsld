# SPDX-License-Identifier: MIT
import hashlib
import json
import os
from pathlib import Path
import runpy
import socket
import sys
import tempfile
import unittest
from unittest.mock import patch

session = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'integration/graphics-kms/wayland-session.py'))
instance = '11111111-2222-3333-4444-555555555555'
card = '/dev/dri/card1'


@unittest.skipUnless(sys.platform == 'linux', 'Linux process and socket identity')
class WaylandSession(unittest.TestCase):
    def test_only_instance_owned_listener_and_graphics_environment(self):
        with tempfile.TemporaryDirectory() as tmp, socket.socket(socket.AF_UNIX) as sock:
            root = Path(tmp)
            proc = root / '123'
            (proc / 'fd').mkdir(parents=True)
            (proc / 'net').mkdir()
            (proc / 'exe').symlink_to('/usr/bin/compositor')
            (proc / 'fd/1').symlink_to('socket:[12345]')
            env = (f'WSX_DESKTOP_INSTANCE={instance}\0XDG_RUNTIME_DIR={root}\0AQ_DRM_DEVICES={card}\0'
                   'WAYLAND_DISPLAY=wayland-0\0LD_PRELOAD=unused\0VN_PERF=none\0')
            (proc / 'environ').write_text(env)
            path = root / 'wayland-1'
            sock.bind(str(path))
            sockets = proc / 'net/unix'
            line = f'0: 2 0 00010000 0001 01 12345 {path}\n'
            sockets.write_text(line + line.replace('12345', '12346'))
            def locate():
                return session['locate'](instance, card, 'compositor', root)
            pid, selected, _ = locate()
            self.assertEqual(pid, 123)
            self.assertEqual(selected['WAYLAND_DISPLAY'], 'wayland-1')
            self.assertEqual(selected['VN_PERF'], 'none')
            self.assertNotIn('LD_PRELOAD', selected)
            for bad in ('', line * 2, line.replace('12345', '23456'), line.replace('00010000', '00000000')):
                sockets.write_text(bad)
                with self.assertRaises(ValueError):
                    locate()
            sockets.write_text(line)
            for bad in (env.replace(card, '/dev/dri/card2'), env.replace(instance, 'other'), env + 'VN_PERF=x'):
                (proc / 'environ').write_text(bad)
                with self.assertRaises(ValueError):
                    locate()
            (proc / 'environ').write_text(env)
            (root / '124').mkdir()
            (root / '124/exe').symlink_to('/usr/bin/compositor')
            (root / '124/environ').write_text(env)
            with self.assertRaises(ValueError):
                locate()

    def test_process_socket_and_runner_must_stay_bound(self):
        collect = session['collect']
        pid = os.getpid()
        selected = (pid, {}, (1, 2))
        peer = f'Wayland peer pid={pid} uid=1000'
        base = dict(instance=instance, card=card, kernel='k', render='render', nodes=['a', 'b'],
                    observer_sha256={'run-probes.py': 'abc'})
        witness = dict(base, processes={'compositor': pid})
        result = dict(base, probes=[dict(lines=[peer])])
        def run(reply, end=selected):
            with patch.object(os, 'geteuid', return_value=1000), \
                 patch.dict(session['runner'], session_device=lambda *_: None), \
                 patch.dict(collect.__globals__, locate=unittest.mock.Mock(side_effect=[selected]*3 + [end])), \
                 patch('subprocess.check_output', side_effect=[json.dumps(witness), json.dumps(reply)]):
                return collect(instance, card, 'compositor', Path.cwd())
        digest = hashlib.sha256(Path(session['__file__']).read_bytes()).hexdigest()
        self.assertEqual(run(result), {
            'gpu-wayland': dict(result, wayland_session_sha256=digest),
            'desktop-processes': dict(witness, wayland_session_sha256=digest)})
        with patch.object(Path, 'read_bytes', side_effect=[b'first', b'second']):
            with self.assertRaisesRegex(ValueError, 'observer changed'):
                run(result)
        for bad in (dict(result, probes=[dict(lines=[peer + '0'])]), dict(result, nodes=['a', 'c']),
                    dict(result, observer_sha256={'run-probes.py': 'xyz'})):
            with self.assertRaises(ValueError):
                run(bad)
        with self.assertRaises(ValueError):
            run(result, (pid, {}, (1, 3)))
