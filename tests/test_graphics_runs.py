import json
from copy import deepcopy
from pathlib import Path
import runpy
import unittest

checks = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/check-graphics-runs.py'))


class GraphicsRunChecks(unittest.TestCase):
    def test_gpu_suites_cannot_mix_hardware_or_drop_a_readback(self):
        check = checks['check_probes']
        session = dict(instance='fixture', kernel='test', card='/dev/dri/card3',
                       render='/dev/dri/renderD131', nodes=['226:3', '226:131'])

        def probe(name, *lines):
            return dict(name=name, sha256='a' * 64, status=0, lines=list(lines))

        dma = ['Producer testgpu driver', 'Consumer testgpu driver']
        for fmt in (44, 37, 50, 43, 97):
            for w, h in [(257, 129), (1005, 1015)]:
                pitch = w * (8 if fmt == 97 else 4)
                dma.append(f'PASS DMA-BUF format={fmt} {w}x{h} modifier=7f57535800000001 '
                           f'pitch={pitch} sync=fd bytes={pitch*h} after_producer_free=1')
        kms = dict(session, stage='kms', probes=[
            probe('dumb', *['PASS dumb/fb/prime ' + size for size in ('32x32', '257x129', '1920x1080')]),
            probe('gbm-share', 'PASS GBM shared modifier=0x7f57535800000001 stride=1028'),
            probe('vulkan-dmabuf', *dma),
            probe('cpu-scanout', 'KMS pattern=0 frame=0 size=800x600', 'KMS pattern=1 frame=2 size=800x600',
                  'KMS pattern=2 frame=34 size=800x600',
                  'PASS CPU modeset, 2 DIRTYFB, 32 page flips with exclusive FLUSH acknowledgements')])
        x11 = dict(session, stage='x11', probes=[
            probe('dri3', 'DRI3 opened=226:3 expected render=226:131',
                  'PASS DRI3 1.2 pixmap write/read and GBM reimport modifier=7f57535800000001 stride=1028'),
            probe('vulkan-xcb', 'WSI GPU=testgpu vendor=1af4 device=1050 driver=driver',
                  'WSI swapchain=755x566 images=3 recreated=0', 'WSI pattern=3 XCB samples=9',
                  'WSI pattern=4 XCB samples=9', 'WSI swapchain=656x492 images=3 recreated=1',
                  'WSI pattern=5 XCB samples=9', 'PASS Vulkan XCB WSI 32 presents, resize and 27 verified XCB samples')])
        self.assertEqual(check(kms, x11, 'fixture', 'test')['sync_fds'], 10)
        for edit in (lambda k, x: x.update(instance='other'),
                     lambda k, x: k['probes'][0].update(status=False),
                     lambda k, x: k['probes'][2]['lines'].pop(),
                     lambda k, x: k['probes'][2]['lines'].reverse(),
                     lambda k, x: x['probes'][0]['lines'].__setitem__(0, 'DRI3 opened=226:2 expected render=226:131'),
                     lambda k, x: x['probes'][1]['lines'].__setitem__(4, 'WSI swapchain=755x566 images=3 recreated=1')):
            a, b = deepcopy(kms), deepcopy(x11)
            edit(a, b)
            with self.assertRaises(ValueError):
                check(a, b, 'fixture', 'test')

    def test_require_complete_ordered_drain_for_same_session(self):
        check = checks['check_retirement']
        summary = json.dumps({'created': 5, 'retired': 5, 'released': True})
        done = 'WSX_NATIVE: SectionFS retired instance=one guest=closed gpu=drained broker=closed'
        self.assertEqual(check([summary, done], 'one')['retired'], 5)
        for lines in ([summary], [done], [summary, summary, done], [done, summary],
                      [summary, done.replace('one', 'two')],
                      [summary.replace('true', 'false'), done],
                      [summary.replace('5', '6', 1), done],
                      [summary, 'SectionFS drain phase=open-context', done]):
            with self.subTest(lines=lines), self.assertRaises(ValueError):
                check(lines, 'one')

    def test_swapchain_handoff_needs_a_fresh_present(self):
        check = checks['check_presentation']
        log = 'WSX_RENDERER: INFO renderer: vkr: WSX_'
        begin = log + 'PRESENT_OPEN: resource=9 result=0'
        success = log + 'PRESENT_FRAME: resource=9 result=0'
        active = log + 'SWAPCHAIN_ACTIVE: context=3 resource=9 width=800 height=600 source_complete=1'
        next_owner = log + 'SWAPCHAIN_HANDOFF: previous=3 next=7 result=0'
        opened = log + 'PRESENT_OPEN: resource=18 result=0'
        active2 = active.replace('context=3 resource=9', 'context=7 resource=18')
        busy = log + 'PRESENT_DEFER: reason=native_window_in_use before_source_submit=1'
        start = [begin, active, success]
        self.assertEqual(check([begin, success]), [])
        self.assertEqual(check(start + [next_owner, opened, active2]), [3, 7])
        self.assertEqual(check(start + [next_owner, opened, busy, active2]), [3, 7])
        for sample in ([], [begin], [begin, success, opened, busy], start + [next_owner],
                       start + [next_owner, opened, busy, success], start + [next_owner, opened, active],
                       start + [next_owner.replace('result=0', 'result=2'), opened, active2],
                       start + [next_owner.replace('previous=3', 'previous=2'), opened, active2],
                       start + [log + 'PRESENT_REJECT: reason=native_window_in_use attempts=5']):
            with self.subTest(sample=sample), self.assertRaises(ValueError):
                check(sample)

    def test_pixel_samples_are_bound_to_the_session(self):
        check = checks['check_patterns']
        owner = dict(instance='fixture', pid=123, creation_filetime='12345')
        valid = dict(owner, suite='all', passed=True, patterns=list(range(6)), markers=list(range(6)),
                     points_per_pattern=9, observations_per_pattern=2)
        check(valid, owner)
        for change in (dict(pid=124), dict(creation_filetime='12346'), dict(suite='kms'),
                       dict(patterns=[0, 1, 2, 3, 4, 4]), dict(patterns=[False, 1, 2, 3, 4, 5]),
                       dict(markers=[0, 1, 2]), dict(passed=False), dict(observations_per_pattern=1)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                check(dict(valid, **change), owner)

    def test_hardware_desktop_and_artifact_coverage(self):
        coverage = checks['coverage']
        case = dict(distro='fixture', desktop='xfce', vendor=1, device=2,
                    kernel='kernel', module='a' * 64, guest='b' * 64)
        run = dict(case, instance='one')
        self.assertEqual(coverage([run], [case]), [])
        for key in case:
            other = dict(case, **{key: 'c' * 64 if key in ('module', 'guest') else 'other'})
            self.assertEqual(coverage([run], [case, other]), [other])
        with self.assertRaises(ValueError):
            coverage([run, run], [case])
        with self.assertRaises(ValueError):
            coverage([run], [{}])
