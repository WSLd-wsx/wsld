# SPDX-License-Identifier: MIT
from pathlib import Path
import runpy
import unittest

probe = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'integration/venus-webgpu/firefox-regression.py'))
verify = probe['verify']


def fixture():
    rows = {}
    for name in probe['EXPECTED']:
        alpha = 128 if name in ('RGBA8 resized', 'RGBA8 transparent') else 255
        pixel = [0, alpha, 0, alpha] if name != 'RGBA8 presentation only' else None
        rows[name] = dict(name=name, status='pass', pixel=pixel, resized=[])
    rows['RGBA8 resized']['resized'] = [
        dict(size=size, pixel=[0, 128, 0, 128]) for size in ([641, 359], [257, 129], [1005, 1015])]
    return dict(featureLevel='core', results=list(rows.values())), rows


class FirefoxRegression(unittest.TestCase):
    def test_resize_readback_and_transparent_alpha(self):
        report, rows = fixture()
        self.assertTrue(verify(report, 'core'))
        for invalid in ([0, 255, 0, 255], [0, 128, 0, 0], [False, 128, 0, 128], None):
            rows['RGBA8 resized']['resized'][1]['pixel'] = invalid
            self.assertFalse(verify(report, 'core'))
        rows['RGBA8 resized']['resized'].pop(1)
        self.assertFalse(verify(report, 'core'))

    def test_require_all_cases_and_matching_feature_level(self):
        report, rows = fixture()
        self.assertFalse(verify(report, 'compatibility'))
        rows['RGBA8 presentation only']['pixel'] = [0, 128, 0, 128]
        self.assertFalse(verify(report, 'core'))
        rows['RGBA8 presentation only']['pixel'] = None
        report['results'][0] = report['results'][1]
        self.assertFalse(verify(report, 'core'))
        for invalid in (None, {}, {'error': 'WebGPU is unavailable'}, dict(featureLevel='core', results=None)):
            self.assertFalse(verify(invalid, 'core'))

    def test_only_expected_feature_skips_are_valid(self):
        report, rows = fixture()
        rows['BGRA8 storage'].update(status='unavailable', feature='bgra8unorm-storage')
        self.assertTrue(verify(report, 'core'))
        rows['RGBA8 sRGB view'].update(status='unavailable', feature='core view formats')
        self.assertFalse(verify(report, 'core'))
        report['featureLevel'] = 'compatibility'
        self.assertTrue(verify(report, 'compatibility'))
        rows['RGBA8 storage'].update(status='unavailable', feature='bgra8unorm-storage')
        self.assertFalse(verify(report, 'compatibility'))
