"""Incremental publication must preserve the complete consumer inventory."""
import hashlib
import json
from pathlib import Path
import runpy
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

SCRIPTS = Path(__file__).resolve().parents[1] / 'scripts'
with patch.object(sys, 'path', [str(SCRIPTS), *sys.path]):
    planner = runpy.run_path(str(SCRIPTS / 'plan-kernel-release.py'))


def target(version, missing=False):
    return dict(tag='linux-msft-wsl-' + version.split('-')[0], version=version,
                missing=missing, wsl_releases=[])


class KernelPlanTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.work = Path(temp.name)
        self.old = target('6.18.58.1-1')
        self.new = target('6.18.64.2-1', True)
        self.previous = Mock(tag='wsx-kernel-12-1')
        self.previous.unchanged.return_value = True

    def planned(self, items, force=False):
        planner['plan'](items, self.previous, {}, force, self.work, '13-1')
        return (self.work / 'wsx-targets.tsv').read_text()

    def test_new_version_builds_alone_and_publishes_both(self):
        result = self.planned([self.old, self.new])
        self.assertEqual(result, 'linux-msft-wsl-6.18.64.2\t6.18.64.2-1\n')
        self.assertEqual((self.work / 'wsx-complete.tsv').read_text(),
                         'linux-msft-wsl-6.18.58.1\t6.18.58.1-1\n' + result)
        self.previous.stage.assert_called_once_with(
            '6.18.58.1-1', '13-1', self.work / 'wsx-rebuilt-kernels/6.18.58.1-1')

    def test_unchanged_skips_publication_and_manual_refresh_rebuilds(self):
        self.assertEqual(self.planned([self.old]), '')
        self.assertIn('6.18.58.1-1', self.planned([self.old], True))
        self.previous.stage.assert_not_called()

    def test_changed_inputs_and_first_release_build(self):
        self.previous.unchanged.return_value = False
        self.assertIn('6.18.58.1-1', self.planned([self.old]))
        self.previous = None
        self.assertIn('6.18.64.2-1', self.planned([self.new]))

    def test_source_and_toolchain_pins_invalidate_reuse(self):
        inputs = planner['compile_inputs']
        old = {'kernel-modules/driver.c': 'a', 'scripts/prepare-kernel-toolchain.py': 'b'}
        for key in old:
            self.assertNotEqual(inputs(old), inputs({**old, key: 'changed'}))
        self.assertEqual(inputs(old), inputs({**old, '@runner-dependencies': 'new',
                                             'core/guest/desktop-control.py': 'new'}))

    def test_bad_download_and_unsafe_name_fail_closed(self):
        asset = dict(name='modules.tar.gz', size=3, digest='sha256:' + '0'*64)
        release = planner['Release'](dict(tag_name='wsx-kernel-12-1', assets=[asset]),
                                     self.work / 'cache')
        (release.cache / asset['name']).write_bytes(b'bad')
        with self.assertRaisesRegex(ValueError, 'identity mismatch'):
            release.fetch(asset['name'])
        with self.assertRaisesRegex(ValueError, 'Unsafe'):
            release.fetch('../outside')

    def test_reuse_retains_binary_and_rebinds_review(self):
        version = self.old['version']
        old = version + '-12-1'
        new = version + '-13-1'
        archive = f'modules_{version}.tar.gz'
        review = f'source-review-{old}.json'
        assets = {archive: b'original', f'modules_{old}.json': b'{}', 'snapshot': b'proof',
                  review: json.dumps(dict(binding=dict(kernel_version=version),
                                          source_correspondence_verified=True)).encode()}

        def descriptor(name):
            return dict(asset=name, bytes=len(assets[name]), sha256=hashlib.sha256(assets[name]).hexdigest())

        source = dict(source_review=descriptor(review), snapshot_evidence=descriptor('snapshot'),
                      module_archive=descriptor(archive))
        assets[f'source-materials-{old}.json'] = json.dumps(source).encode()
        sums = ''.join(f"{descriptor(n)['sha256']}  ./{n}\n" for n in assets)
        assets['SHA256SUMS-' + old] = sums.encode()
        inventory = [dict(name=n, size=len(data), digest='sha256:' + descriptor(n)['sha256'])
                     for n, data in assets.items()]
        release = planner['Release'](dict(tag_name='wsx-kernel-12-1', assets=inventory),
                                     self.work / 'cache')
        for name, data in assets.items():
            (release.cache / name).write_bytes(data)
        output = self.work / 'output'
        with patch.dict(planner['review'], report=lambda *args: dict(binding=dict(kernel_version=version))):
            release.stage(version, '13-1', output)
        self.assertEqual((output / archive).read_bytes(), b'original')
        manifest = json.loads((output / f'source-materials-{new}.json').read_bytes())
        self.assertEqual(manifest['original_kernel_release'], release.tag)
        self.assertEqual(manifest['source_review']['asset'], f'source-review-{new}.json')
        for line in (output / ('SHA256SUMS-' + new)).read_text().splitlines():
            digest, name = line.split()
            self.assertEqual(digest, hashlib.sha256((output / name).read_bytes()).hexdigest())
