#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Serve the local WebGPU tests once to an isolated distribution Firefox profile."""
import argparse
import http.server
import json
import os
from pathlib import Path
import secrets
import shutil
import subprocess
import sys
import tempfile
import time

EXPECTED = {
    'Indirect mesh',
    'RGBA8 opaque', 'RGBA8 transparent', 'RGBA8 presentation only', 'RGBA8 sRGB view',
    'BGRA8 opaque', 'BGRA8 sRGB view', 'RGBA8 resized', 'RGBA8 storage', 'BGRA8 storage',
}


def verify_mesh(row):
    if (row.get('status') != 'pass' or row.get('format') not in ('rgba8unorm', 'bgra8unorm')
            or not isinstance(row.get('frames'), list) or len(row['frames']) != 2):
        return False
    palette = [[0, 0, 255, 255], [0, 255, 0, 255], [255, 0, 0, 255]]
    for frame, ids in zip(row['frames'], ([2, 1, 1, 0], [1, 2, 1, 0])):
        if (not isinstance(frame, dict) or frame.get('objects') != ids
                or frame.get('pixels') != [palette[i] for i in ids]
                or any(type(i) is not int for i in frame['objects'])
                or any(type(c) is not int for pixel in frame['pixels'] for c in pixel)):
            return False
    return True


def verify(report, level):
    if (not isinstance(report, dict) or 'error' in report or level not in ('core', 'compatibility')
            or report.get('featureLevel') != level):
        return False
    rows = report.get('results', [])
    if (not isinstance(rows, list) or len(rows) != len(EXPECTED)
            or any(not isinstance(r, dict) or not isinstance(r.get('name'), str) for r in rows)
            or {r['name'] for r in rows} != EXPECTED):
        return False
    for row in rows:
        name = row['name']
        if 'error' in row:
            return False
        if name == 'Indirect mesh':
            if not verify_mesh(row):
                return False
            continue
        if row.get('status') == 'unavailable':
            if name == 'BGRA8 storage' and row.get('feature') == 'bgra8unorm-storage':
                continue
            if level == 'compatibility' and name.endswith(' sRGB view') and row.get('feature') == 'core view formats':
                continue
            return False
        if (row.get('status') != 'pass' or 'pixel' not in row
                or not isinstance(row.get('resized'), list)):
            return False
        sizes = [[641, 359], [257, 129], [1005, 1015]] if name == 'RGBA8 resized' else []
        if (len(row['resized']) != len(sizes)
                or any(not isinstance(v, dict) or v.get('size') != size
                       for v, size in zip(row['resized'], sizes))):
            return False
        if name == 'RGBA8 presentation only':
            if row['pixel'] is not None:
                return False
            continue
        expected = [0, 128, 0, 128] if name in ('RGBA8 transparent', 'RGBA8 resized') else [0, 255, 0, 255]
        for pixel in [row['pixel']] + [v.get('pixel') for v in row['resized']]:
            if (not isinstance(pixel, list) or len(pixel) != 4 or
                    any(type(x) is not int or not 0 <= x <= 255 or abs(x - y) > 1
                        for x, y in zip(pixel, expected))):
                return False
    return True


def run(executable, level):
    if not os.getuid() or not (os.getenv('DISPLAY') or os.getenv('WAYLAND_DISPLAY')):
        raise ValueError('Use the admitted non-root graphical session')
    content = Path(__file__).with_name('canvas-regression.html').read_bytes()
    content += b"""<script>
    const timer = setInterval(() => {
      if (!window.wsxCanvasRegression) return;
      clearInterval(timer);
      fetch(location.pathname, {method:'POST', body: JSON.stringify(window.wsxCanvasRegression)})
        .then(response => { if (response.ok) window.close(); });
    }, 100);
    </script>"""
    ticket = '/' + secrets.token_hex(20)
    received = []

    class Serve(http.server.BaseHTTPRequestHandler):
        def setup(self):
            super().setup()
            self.connection.settimeout(2)

        def log_message(self, *args):
            pass

        def do_GET(self):
            if self.path != ticket + '?featureLevel=' + level:
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header('Content-Type', 'text/html; charset=utf-8')
            self.send_header('Content-Length', str(len(content)))
            self.send_header('Cache-Control', 'no-store')
            self.send_header('Referrer-Policy', 'no-referrer')
            self.end_headers()
            self.wfile.write(content)

        def do_POST(self):
            length = self.headers.get('Content-Length', '')
            if (self.path != ticket or received or len(length) > 5 or not length.isdecimal()
                    or not 0 < int(length) <= 32768
                    or self.headers.get('Origin') != origin):
                self.send_error(400)
                return
            received.append(self.rfile.read(int(length)))
            self.send_response(204)
            self.end_headers()

    with http.server.HTTPServer(('127.0.0.1', 0), Serve) as server:
        server.timeout = 0.5
        origin = f'http://127.0.0.1:{server.server_port}'
        profile = tempfile.mkdtemp(prefix='wsx-webgpu-')
        child = None
        try:
            # Keep browser background HTTP(S) requests off the network.
            # The local test origin bypasses the unused loopback proxy.
            prefs = {'network.proxy.type': 1, 'network.proxy.http': '127.0.0.1',
                     'network.proxy.http_port': 1, 'network.proxy.ssl': '127.0.0.1',
                     'network.proxy.ssl_port': 1, 'network.proxy.no_proxies_on': '127.0.0.1',
                     'network.captive-portal-service.enabled': False,
                     'network.connectivity-service.enabled': False,
                     'network.dns.disablePrefetch': True, 'network.prefetch-next': False,
                     'dom.allow_scripts_to_close_windows': True, 'browser.shell.checkDefaultBrowser': False,
                     'browser.startup.homepage_override.mstone': 'ignore'}
            Path(profile, 'user.js').write_text(''.join(
                f'user_pref({json.dumps(k)}, {json.dumps(v)});\n' for k, v in prefs.items()))
            child = subprocess.Popen([executable, '--no-remote', '--new-instance', '--profile', profile,
                                      origin + ticket + '?featureLevel=' + level], stdin=subprocess.DEVNULL,
                                     stdout=sys.stderr)
            deadline = time.monotonic() + 60
            while not received and time.monotonic() < deadline and child.poll() is None:
                server.handle_request()
            if not received:
                raise RuntimeError(f'No Firefox WebGPU receipt, browser status={child.poll()}')
            report = json.loads(received[0])
            if not verify(report, level):
                print(json.dumps(report, separators=(',', ':')), file=sys.stderr, flush=True)
                raise RuntimeError('Firefox WebGPU checks failed')
            if child.wait(timeout=15) != 0:
                raise RuntimeError('Firefox exited unsuccessfully')
            return report
        finally:
            if child and child.poll() is None:
                child.terminate()
                child.wait(timeout=15)
            shutil.rmtree(profile)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--firefox', default='/usr/bin/firefox-esr')
    parser.add_argument('--level', choices=['core', 'compatibility'], default='core')
    args = parser.parse_args()
    print(json.dumps(run(args.firefox, args.level), separators=(',', ':')))
    print('PASS Firefox WebGPU indirect mesh, canvas, resize, storage texture and pixel readback')
