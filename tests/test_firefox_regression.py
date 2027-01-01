# SPDX-License-Identifier: MIT
from pathlib import Path
import hashlib
import runpy
import unittest

probe = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'integration/venus-webgpu/firefox-regression.py'))
verify = probe['verify']


def fixture():
    rows = {}
    for name in probe['EXPECTED']:
        if name == 'Indirect mesh':
            red, green, blue = [255, 0, 0, 255], [0, 255, 0, 255], [0, 0, 255, 255]
            rows[name] = dict(name=name, status='pass', format='bgra8unorm', frames=[
                dict(objects=[2, 1, 1, 0], pixels=[red, green, green, blue]),
                dict(objects=[1, 2, 1, 0], pixels=[green, red, green, blue])])
            continue
        alpha = 128 if name in ('RGBA8 resized', 'RGBA8 transparent') else 255
        pixel = [0, alpha, 0, alpha] if name != 'RGBA8 presentation only' else None
        rows[name] = dict(name=name, status='pass', pixel=pixel, resized=[])
    rows['RGBA8 resized']['resized'] = [
        dict(size=size, pixel=[0, 128, 0, 128]) for size in ([641, 359], [257, 129], [1005, 1015])]
    return dict(featureLevel='core', results=list(rows.values())), rows


class FirefoxRegression(unittest.TestCase):
    def test_session_checker_requires_both_levels_and_exact_test_sources(self):
        root = Path(__file__).resolve().parents[1]
        check = runpy.run_path(str(root / 'scripts/check-graphics-runs.py'))['check_firefox']
        suite = root / 'integration/venus-webgpu'
        hashes = dict(browser='a' * 64,
                      runner=hashlib.sha256((suite / 'firefox-regression.py').read_bytes()).hexdigest(),
                      page=hashlib.sha256((suite / 'canvas-regression.html').read_bytes()).hexdigest())
        core, _ = fixture()
        compat, _ = fixture()
        compat['featureLevel'] = 'compatibility'
        reports = dict(core=core, compatibility=compat)
        self.assertEqual(check(dict(hashes=hashes, reports=reports)), hashes)
        for change in [dict(page='0' * 64), dict(runner='0' * 64), dict(browser='invalid')]:
            with self.assertRaises(ValueError):
                check(dict(hashes=dict(hashes, **change), reports=reports))
        for bad in [dict(core=core), dict(core=compat, compatibility=core), []]:
            with self.assertRaises(ValueError):
                check(dict(hashes=hashes, reports=bad))

    def test_mesh_requires_depth_order_motion_and_resolved_colors(self):
        for field, invalid in [('objects', [2, 1, 1, 0]), ('objects', [True, 2, 1, 0]),
                               ('objects', [1, 1, 1, 0]), ('pixels', [[0, 0, 0, 255]] * 4)]:
            report, rows = fixture()
            row = rows['Indirect mesh']
            row['format'] = 'rgba8unorm'
            self.assertTrue(verify(report, 'core'))
            row['frames'][1][field] = invalid
            self.assertFalse(verify(report, 'core'))
        for change in (dict(status='unavailable'), dict(frames=[]), dict(format='unknown')):
            report, rows = fixture()
            rows['Indirect mesh'].update(change)
            self.assertFalse(verify(report, 'core'))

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
