# SPDX-License-Identifier: MIT
import hashlib
import io
import json
from pathlib import Path
import runpy
import struct
import tarfile
import tempfile
import unittest
from unittest.mock import patch

tool = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/prepare-graphics-matrix.py'))
prepare = tool['prepare']


def meta(data):
    return dict(bytes=len(data), sha256=hashlib.sha256(data).hexdigest())


class MatrixPreparation(unittest.TestCase):
    def scheduled(self, **options):
        for name in (*tool['checks']['KMS_BINARIES'], 'vulkan-wayland'):
            (self.root / name).write_bytes(name.encode())
        cases = prepare(self.root, [dict(self.case, **options)], self.root)
        job, = tool['schedule'](cases)
        self.assertEqual(job['case'], cases[0])
        return job['sessions']

    def test_schedule_direct_import_lifetimes(self):
        for conflict in ('direct-live', 'direct-fb-only', 'direct-after-exit', 'direct-release-orders'):
            with self.assertRaises(ValueError):
                self.scheduled(kms_suites=['direct'], required_probes=sorted(['direct-imported', conflict]))
        for mode, flags in [('direct-live', []), ('direct-early-import', ['--direct-after-exit']),
                            ('direct-imported', ['--direct-imported']),
                            ('direct-late-import', ['--direct-after-exit', '--direct-late-import'])]:
            sessions = self.scheduled(kms_suites=['direct', 'direct-rgb30'], min_runs=2,
                                      required_probes=['delayed', mode, 'gbm-implicit-rgb30', 'layouts'],
                                      required_layouts=['opaque', 'linear'])
            self.assertEqual([s['window_suite'] for s in sessions], ['all', 'rgb30'])
            for session, suite in zip(sessions, ['--direct', '--direct-rgb30']):
                self.assertEqual(session['repetitions'], 2)
                kms, x11 = session['stages']
                self.assertEqual(x11, ['x11'])
                self.assertEqual(kms[0], 'kms')
                self.assertCountEqual(kms[1:], [suite, *flags, '--delayed', '--linear',
                                                '--layouts', '--gbm-implicit-rgb30'])

    def test_schedule_pattern_and_desktop_selection(self):
        for suite in (*tool['checks']['KMS_VARIANTS'], 'standard'):
            session, = self.scheduled(kms_suites=[suite])
            kms, x11 = session['stages']
            self.assertEqual(kms, ['kms'] if suite == 'standard' else ['kms', '--' + suite])
            if suite in ('rgb4444', 'rgb5551', 'unorm16', 'rgb30'):
                self.assertEqual(session['window_suite'], suite)
        session, = self.scheduled(wayland=True, wayland_readback=True)
        self.assertEqual(session, dict(repetitions=1, stages=[['wayland']]))
        session, = self.scheduled(standard_tokens=True)
        self.assertEqual(session, dict(repetitions=1, stages=[]))

    def test_schedule_layout_constraints(self):
        for requirement, flags in [('damage', ['--pan']), ('gbm-linear-plane', ['--channels', '--linear']),
                                   ('gbm-fb-replay', ['--gbm-rgb30'])]:
            session, = self.scheduled(required_probes=[requirement])
            self.assertEqual(session['stages'][0], ['kms', *flags])
        with self.assertRaisesRegex(ValueError, 'pan'):
            self.scheduled(kms_suites=['packed'], required_probes=['damage'])
        with self.assertRaisesRegex(ValueError, 'Conflicting'):
            self.scheduled(required_probes=['damage', 'direct-live'])
        with self.assertRaisesRegex(ValueError, 'probe-dir'):
            tool['schedule'](prepare(self.root, [dict(self.case, wayland=True)]))

    def test_standard_token_matrix_needs_a_pinned_observation(self):
        plan = dict(self.case, standard_tokens=True)
        with self.assertRaises(ValueError):
            prepare(self.root, [plan])
        case, = prepare(self.root, [plan], self.root)
        script = 'check-graphics-tokens.ps1'
        pins = case['observer_sha256']
        self.assertEqual(set(pins), {script})
        coverage = tool['checks']['coverage']
        run = dict(case, instance='session')
        self.assertEqual(coverage([run], [case]), [])
        self.assertEqual(coverage([dict(run, diagnostic_interactive=True)], [case]), [case])
        for missing in ({}, {script: 'f' * 64}):
            self.assertEqual(coverage([dict(run, observer_sha256=missing)], [case]), [case])

    def test_standard_tokens_require_all_processes_and_reject_filtered_admin(self):
        check = tool['checks']['check_tokens']
        def token(pid):
            return dict(pid=pid, creation_filetime=str(100 + pid), same_user=True, standard=True,
                        elevation_type=1, integrity='S-1-16-8192', elevated=False, administrators=False,
                        hyperv_administrators=False)
        report = dict(instance='fixture', observer_sha256='a' * 64,
                      caller=token(1), native=token(2), session=token(3))
        native = dict(token(2), instance='fixture')
        session = dict(token(3), instance='fixture', registration='distro')
        self.assertEqual(check(report, native, session, 'distro'), 'a' * 64)
        for role in ('caller', 'native', 'session'):
            for change in (dict(elevation_type=3), dict(elevation_type=True), dict(elevated=True),
                           dict(integrity='S-1-16-12288'), dict(administrators=True), dict(standard=False),
                           dict(same_user=False), dict(hyperv_administrators=True)):
                altered = dict(report, **{role: dict(report[role], **change)})
                with self.assertRaises(ValueError):
                    check(altered, native, session, 'distro')
        for change in (dict(pid=4), dict(creation_filetime='104'), dict(instance='other'), dict(registration='other')):
            with self.assertRaises(ValueError):
                check(report, native, dict(session, **change), 'distro')

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.runtime = self.root / 'graphics/product/zero-copy'
        self.runtime.mkdir(parents=True)
        guest = self.root / 'guest-adapters/xfce'
        guest.mkdir(parents=True)
        names = ['wsx-native-host.exe', 'libvirglrenderer-1.dll', 'wsx-sectionfs-owner',
                 'wsx-sectionfs-broker', 'wsx-sectionfs-relay']
        for name in names:
            (self.runtime / name).write_bytes(b'host')
        manifest = dict(schema_version=1, kind='wsx-native-runtime', mode='zero-copy',
                        native_capabilities=['sectionfs-v1'], owner_configuration_abi=3,
                        files={name: meta(b'host') for name in names})
        (self.runtime / 'component-manifest.json').write_bytes(json.dumps(manifest).encode() + b'\r\n')
        (guest / 'wsx-guest').write_bytes(b'guest')
        (guest / 'manifest.json').write_text(json.dumps(dict(kind='wsx-guest-adapter',
                implementation='xfce', protocol_major=2, schema_version=2, files={'wsx-guest': meta(b'guest')})))
        runtime = meta((self.runtime / 'component-manifest.json').read_bytes())['sha256']
        adapter = meta((guest / 'manifest.json').read_bytes())['sha256']
        self.bundles = json.dumps(dict(schema_version=1, bundles=[
            dict(mode='zero-copy', manifest_sha256=runtime)]), indent=2).encode()
        adapters = json.dumps(dict(adapters=[dict(implementation='xfce', manifest_sha256=adapter)],
                                   schema_version=1), separators=(',', ':')).encode()
        self.launcher = b'MZ\0' + self.bundles + b'\xff' + adapters + b'\x80'
        (self.root / 'wsld.exe').write_bytes(self.launcher)
        self.modules = self.root / 'kernel-modules'
        self.modules.mkdir()
        self.names = sorted(tool['MODULES'])
        self.case = dict(distro='fixture', desktop='xfce', kernel='test', kernel_version='1-1',
                         vendor=123, device=456)
        self.archive(self.names)

    def archive(self, names, module=None):
        path = self.modules / 'modules.tar.gz'
        files = {}
        with tarfile.open(path, 'w:gz') as archive:
            for name in names:
                body = b'wsx_sectionfs_abi=1\0' if name == 'wsx_sectionfs.ko' else name.encode()
                if module:
                    body = module(name, body)
                files[name] = meta(body)
                item = tarfile.TarInfo(name)
                item.size = len(body)
                archive.addfile(item, io.BytesIO(body))
        row = dict(kernel_version='1-1', archive=path.name, **meta(path.read_bytes()))
        (self.modules / 'index.json').write_text(json.dumps(dict(schema_version=1, modules=[row])))
        return files

    def test_offline_module_notes_follow_the_verified_group(self):
        def elf(name, body, declared=20):
            strings = b'\0.shstrtab\0.note.gnu.build-id\0'
            note = struct.pack('<III', 4, declared, 3) + b'GNU\0' + hashlib.sha256(name.encode()).digest()[:20]
            data = bytearray(256)
            data[:6] = b'\x7fELF\x02\x01'
            struct.pack_into('<H', data, 18, 62)
            struct.pack_into('<Q', data, 40, 64)
            struct.pack_into('<HHH', data, 58, 64, 3, 1)
            struct.pack_into('<IIQQQQ', data, 128, 1, 3, 0, 0, 256, len(strings))
            struct.pack_into('<IIQQQQ', data, 192, 11, 7, 0, 0, 256 + len(strings), len(note))
            return bytes(data) + strings + note + body

        inventory = {}
        with self.assertRaisesRegex(ValueError, 'ELF'):
            prepare(self.root, [self.case], inventory=inventory)
        self.archive(self.names, elf)
        case, = prepare(self.root, [self.case], inventory=inventory)
        report = inventory['1-1']
        self.assertFalse(report['runtime_admitted'])
        self.assertEqual(report['manifest_sha256'], case['module_group'])
        gpu = report['files']['virtio-gpu.ko']
        self.assertEqual(gpu['module_name'], 'virtio_gpu')
        self.assertEqual(gpu['build_id'], hashlib.sha256(b'virtio-gpu.ko').hexdigest()[:40])
        self.assertEqual(gpu['sha256'], case['module'])
        # Recreate the read-only sysfs view and the staged module directory.
        runner = runpy.run_path(str(Path(__file__).resolve().parents[1] /
                                   'integration/graphics-kms/run-probes.py'))
        staged = self.root / 'module-group'
        staged.mkdir()
        modules = self.archive(self.names, elf)
        group = dict(schema_version=1, owner_configuration_abi=3, files=modules)
        (staged / 'module-group.json').write_text(json.dumps(group, sort_keys=True, separators=(',', ':')))
        for name, item in report['files'].items():
            body = b'wsx_sectionfs_abi=1\0' if name == 'wsx_sectionfs.ko' else name.encode()
            (staged / name).write_bytes(elf(name, body))
            directory = self.root / 'module' / item['module_name']
            (directory / 'notes').mkdir(parents=True)
            (directory / 'initstate').write_text('live\n')
            (directory / 'notes/.note.gnu.build-id').write_bytes(bytes.fromhex(item['build_note']))
        observe = runner['loaded_module_notes']
        check = tool['checks']['check_loaded_modules']
        record = dict(loaded_module_notes=observe(self.root))
        self.assertTrue(check([(record, False), (record, True)], self.root, case['module_group']))
        self.assertFalse(check([({}, False)], self.root, case['module_group']))
        with self.assertRaisesRegex(ValueError, 'incomplete'):
            check([(record, False), ({}, True)], self.root, case['module_group'])
        provider = self.root / 'module/virtio_msg'
        (provider / 'notes/.note.gnu.build-id').write_bytes(bytes.fromhex(gpu['build_note']))
        changed = dict(loaded_module_notes=observe(self.root))
        with self.assertRaisesRegex(ValueError, 'loaded modules differ'):
            check([(record, False), (changed, True)], self.root, case['module_group'])
        (provider / 'initstate').write_text('going\n')
        with self.assertRaisesRegex(ValueError, 'Inactive module'):
            observe(self.root)
        for invalid in (lambda name, body: elf('same', body),
                        lambda name, body: elf(name, body, 99)):
            self.archive(self.names, invalid)
            with self.assertRaisesRegex(ValueError, 'module build'):
                prepare(self.root, [self.case], inventory={})

    def test_stale_launcher_catalogs_fail_before_scheduling(self):
        path = self.root / 'wsld.exe'
        for image in (self.launcher.replace(b'zero-copy', b'staging-copy'),
                      self.launcher.replace(b'xfce', b'mutter'),
                      self.launcher + self.bundles, self.launcher.replace(self.bundles, b''),
                      self.launcher.replace(b'"bundles":', b'"bundles": [], "bundles":')):
            path.write_bytes(image)
            with self.assertRaises(ValueError):
                prepare(self.root, [self.case])
        path.write_bytes(self.launcher)
        for manifest in (self.runtime / 'component-manifest.json', self.root / 'guest-adapters/xfce/manifest.json'):
            raw = manifest.read_bytes()
            manifest.write_bytes(raw + b'\n')
            with self.assertRaisesRegex(ValueError, 'Launcher does not pin'):
                prepare(self.root, [self.case])
            manifest.write_bytes(raw)

    def test_packaged_launcher_aliases_match_the_tested_binary(self):
        for name in ('wsx.exe', 'wsxdesk.exe'):
            alias = self.root / name
            alias.write_bytes(self.launcher + b'stale')
            with self.assertRaisesRegex(ValueError, 'differs from wsld'):
                prepare(self.root, [self.case])
            alias.write_bytes(self.launcher)
            prepare(self.root, [self.case])

    def test_launcher_is_pinned_independently_of_the_runtime(self):
        original, = prepare(self.root, [self.case])
        coverage = tool['checks']['coverage']
        run = dict(original, instance='old')
        self.assertEqual(coverage([run], [original]), [])
        launcher = self.root / 'wsld.exe'
        launcher.write_bytes(self.launcher + b'new launcher')
        current, = prepare(self.root, [self.case])
        self.assertEqual(current['runtime'], original['runtime'])
        self.assertNotEqual(current['launcher_sha256'], original['launcher_sha256'])
        self.assertEqual(coverage([run], [current]), [current])
        legacy = dict(run)
        legacy.pop('launcher_sha256')
        self.assertEqual(coverage([legacy], [current]), [current])
        unpinned = dict(original, min_runs=2)
        unpinned.pop('launcher_sha256')
        self.assertEqual(coverage([run, dict(current, instance='new')], [unpinned]), [unpinned])
        with self.assertRaises(ValueError):
            prepare(self.root, [dict(self.case, launcher_sha256='a'*64)])
        for invalid in ('short', None, 0):
            with self.assertRaises(ValueError):
                coverage([], [dict(current, launcher_sha256=invalid)])
        launcher.write_bytes(b'')
        with self.assertRaises(ValueError):
            prepare(self.root, [self.case])
        launcher.unlink()
        with self.assertRaises(ValueError):
            prepare(self.root, [self.case])

    def test_exact_artifacts_and_shared_group(self):
        files = self.archive(self.names)
        rows = prepare(self.root, [self.case, dict(self.case, vendor=321)])
        group = dict(schema_version=1, owner_configuration_abi=3, files=files)
        raw = json.dumps(group, sort_keys=True, separators=(',', ':')).encode()
        for row in rows:
            self.assertEqual(row['module_group'], meta(raw)['sha256'])
            self.assertEqual(row['module'], files['virtio-gpu.ko']['sha256'])
            self.assertEqual(row['runtime'], meta((self.runtime / 'component-manifest.json').read_bytes())['sha256'])
            self.assertNotIn('kernel_version', row)
        self.assertEqual(rows[1]['vendor'], 321)

    def test_plan_preserves_adapter_specific_probe_requirements(self):
        full = dict(self.case, kms_suites=['channels', 'direct'], required_layouts=['opaque'],
                    required_probes=['atomic', 'gbm-implicit', 'layouts', 'pending'])
        rows = prepare(self.root, [full, dict(self.case, vendor=321)])
        for key in ('kms_suites', 'required_layouts', 'required_probes'):
            self.assertEqual(rows[0][key], full[key])
            self.assertNotIn(key, rows[1])
        with self.assertRaises(ValueError):
            prepare(self.root, [dict(full, required_probes=['unknown'])])

    def test_reject_changed_artifacts(self):
        for path in [self.runtime / 'libvirglrenderer-1.dll', self.modules / 'modules.tar.gz',
                     self.root / 'guest-adapters/xfce/wsx-guest']:
            data = path.read_bytes()
            path.write_bytes(bytes(len(data)))
            with self.subTest(path=path), self.assertRaises(ValueError):
                prepare(self.root, [self.case])
            path.write_bytes(data)

    def test_reject_wrong_group(self):
        for names in [self.names[:-1], self.names + self.names[:1], self.names + ['../other']]:
            self.archive(names)
            with self.assertRaises(ValueError):
                prepare(self.root, [self.case])

    def test_reject_bad_plan(self):
        for change in [dict(kernel_version='missing'), dict(guest='a' * 64), dict(desktop='../xfce')]:
            with self.assertRaises(ValueError):
                prepare(self.root, [dict(self.case, **change)])
        with self.assertRaises(ValueError):
            prepare(self.root, [self.case, self.case])

    def test_probe_pins_follow_each_required_suite(self):
        directory = self.root / 'bin'
        directory.mkdir()
        checks = tool['checks']
        for name in (*checks['KMS_BINARIES'], 'vulkan-wayland'):
            (directory / name).write_bytes(name.encode())
        plan = [dict(self.case, required_layouts=['opaque']), dict(self.case, wayland=True)]
        kms, wayland = prepare(self.root, plan, directory)
        self.assertEqual(set(kms['probe_sha256']), set(checks['KMS_BINARIES']))
        self.assertEqual(wayland['probe_sha256'], {'vulkan-wayland': meta(b'vulkan-wayland')['sha256']})
        a = dict(kms, instance='a', probes=dict(binaries=kms['probe_sha256']))
        b = dict(wayland, instance='b', wayland=dict(binary=wayland['probe_sha256']['vulkan-wayland']))
        self.assertEqual(checks['coverage']([a, b], [kms, wayland]), [])
        for row in (a, b):
            scripts = {'run-probes.py', 'check-window-patterns.ps1'} if row is a else {'run-probes.py'}
            self.assertEqual(set(row['observer_sha256']), scripts)
            old = dict(row)
            old.pop('observer_sha256')
            plan_cases = [kms if row is a else wayland]
            self.assertEqual(checks['coverage']([old], plan_cases), plan_cases)
            stale = dict(row, observer_sha256={'run-probes.py': 'f' * 64})
            self.assertEqual(checks['coverage']([stale], plan_cases), plan_cases)
        for name, case in (('gbm-share', kms), ('vulkan-wayland', wayland)):
            (directory / name).write_bytes(b'rebuilt')
            updated = prepare(self.root, plan, directory)
            changed = updated[0 if case is kms else 1]
            self.assertEqual(checks['coverage']([a, b], [changed]), [changed])
            (directory / name).write_bytes(name.encode())
        for pins in ({}, None, {'gbm-share': 'a' * 64}, {'vulkan-wayland': 'bad'}):
            with self.assertRaises(ValueError):
                checks['coverage']([], [dict(wayland, probe_sha256=pins)])
        with self.assertRaises(ValueError):
            prepare(self.root, [dict(self.case, probe_sha256=kms['probe_sha256'])])
        (directory / 'gbm-share').unlink()
        with self.assertRaises(ValueError):
            prepare(self.root, plan, directory)

    def test_desktop_observers_are_pinned_and_consistent(self):
        checks = tool['checks']
        case = dict(self.case, desktop_processes=['xfce4-session', 'xfwm4'])
        result, = prepare(self.root, [case], self.root)
        pins = result['observer_sha256']
        self.assertEqual(set(pins), {'run-probes.py', 'desktop-processes.py'})
        desktop = dict(observer_sha256=pins)
        probe = dict(observer_sha256={'run-probes.py': pins['run-probes.py']})
        self.assertEqual(checks['observer_hashes']([(desktop, True), (probe, False)]), pins)
        self.assertEqual(checks['observer_hashes']([({}, False)]), {})
        for bad in [{}, desktop, {'observer_sha256': {'run-probes.py': 'a' * 64}}]:
            with self.assertRaises(ValueError):
                checks['observer_hashes']([(desktop, True), (bad, False)])
        with self.assertRaises(ValueError):
            prepare(self.root, [dict(case, observer_sha256=pins)], self.root)

    def test_wayland_session_requires_matching_receipts(self):
        check = tool['checks']['wayland_session_hash']
        record = dict(wayland_session_sha256='a' * 64)
        self.assertEqual(check({}, {}), {})
        self.assertEqual(check(record, record), {'wayland-session.py': 'a' * 64})
        for bad in [{}, dict(wayland_session_sha256='b' * 64), dict(wayland_session_sha256=None)]:
            for pair in [(record, bad), (bad, record)]:
                with self.assertRaises(ValueError):
                    check(*pair)
        for change in [dict(), dict(wayland=True), dict(desktop_processes=['one']),
                       dict(wayland=True, desktop_processes=['one', 'two'])]:
            with self.assertRaises(ValueError):
                self.scheduled(wayland_session=True, **change)

    def test_verify_full_kit_before_kernel_selection(self):
        verify = tool['verify_kit']
        (self.root / 'vulkan-wayland').write_bytes(b'probe')
        plan = [self.case, dict(self.case, kernel='second', wayland=True, device_uuid='b' * 32,
                               wayland_session=True, desktop_processes=['compositor'])]
        cases = prepare(self.root, plan, self.root)
        jobs = tool['schedule'](cases)
        scripts = Path(__file__).resolve().parents[1] / 'integration/graphics-kms'
        for name in cases[1]['observer_sha256']:
            (self.root / name).write_bytes((scripts / name).read_bytes())
        observer = self.root / 'wayland-session.py'
        self.assertTrue(observer.is_file())
        matrix = self.root / 'cases.json'
        saved = self.root / 'schedule.json'
        matrix.write_text(json.dumps(cases))
        saved.write_text(json.dumps(jobs))
        self.assertEqual(verify(self.root, cases, self.root, 'test'), jobs[:1])
        self.assertEqual(verify(self.root, cases, self.root, 'second', 'b' * 32), jobs[1:])
        with self.assertRaisesRegex(ValueError, 'GPU UUID'):
            verify(self.root, cases, self.root, 'test', 'b' * 32)
        with self.assertRaisesRegex(ValueError, 'kernel'):
            verify(self.root, cases, self.root, 'unknown')
        with self.assertRaisesRegex(ValueError, 'cases.json'):
            verify(self.root, cases[:1], self.root, 'test')
        jobs[1]['sessions'][0]['repetitions'] = True
        saved.write_text(json.dumps(jobs))
        with self.assertRaisesRegex(ValueError, 'schedule.json'):
            verify(self.root, cases, self.root, 'test')
        saved.write_text(json.dumps(tool['schedule'](cases)))
        observer.write_bytes(b'stale')
        with self.assertRaisesRegex(ValueError, 'observer mismatch'):
            verify(self.root, cases, self.root, 'test')

    def test_release_requires_pinned_standard_account_and_matching_desktop(self):
        review = tool['checks']['release_matrix']
        for name in (*tool['checks']['KMS_BINARIES'], 'vulkan-wayland'):
            (self.root / name).write_bytes(name.encode())
        stack = dict(self.case, standard_tokens=True, driver_uuid='d'*32, device_uuid='e'*32, node_mask=1)
        probe = dict(stack, required_probes=['atomic'], components={'mesa': '26'})
        login = dict(stack, desktop_processes=['xfce4-session', 'xfwm4'])
        cases = prepare(self.root, [probe, login], self.root)
        review(cases)
        with self.assertRaisesRegex(ValueError, 'Missing compatible desktop'):
            review(cases[:1])
        for change in (dict(kernel='other'), dict(node_mask=2), dict(components={'mesa': '25'}),
                       dict(driver_uuid='f'*32), dict(device_uuid='b'*32), dict(module_group='0'*64)):
            with self.assertRaisesRegex(ValueError, 'Missing compatible desktop'):
                review([cases[0], dict(cases[1], **change)])
        for key in ('launcher_sha256', 'device_uuid', 'driver_uuid', 'node_mask', 'probe_sha256'):
            first = cases[0].copy()
            del first[key]
            with self.assertRaises(ValueError):
                review([first, cases[1]])
        for key in ('launcher_sha256', 'runtime'):
            with self.assertRaisesRegex(ValueError, 'different launchers or runtimes'):
                review([cases[0], dict(cases[1], **{key: 'a'*64})])
        del login['standard_tokens']
        with self.assertRaisesRegex(ValueError, 'standard Windows'):
            review(prepare(self.root, [probe, login], self.root))
        wayland = dict(stack, desktop_processes=['compositor'], wayland=True)
        with self.assertRaisesRegex(ValueError, 'paired compositor'):
            review(prepare(self.root, [wayland], self.root))
        review(prepare(self.root, [dict(wayland, wayland_session=True)], self.root))

    def test_full_kms_requires_all_suites_on_each_pinned_target(self):
        review = tool['checks']['release_matrix']
        for name in tool['checks']['KMS_BINARIES']:
            (self.root / name).write_bytes(name.encode())
        stack = dict(self.case, standard_tokens=True, driver_uuid='d'*32, device_uuid='e'*32, node_mask=1)
        direct = ['direct', 'direct-rgb30']
        suites = sorted({'standard', *tool['checks']['KMS_VARIANTS']} - {'pan', *direct})
        plan = [dict(stack, kms_suites=suites), dict(stack, kms_suites=['pan'], required_probes=['damage']),
                dict(stack, desktop_processes=['xfwm4'])]
        modes = ['direct-live', 'direct-imported', 'direct-early-import', 'direct-late-import']
        plan.extend(dict(stack, kms_suites=direct, required_probes=sorted(
            [mode, 'direct-queue-replay', 'direct-recreate'])) for mode in modes)
        base, pan, login, *paths = prepare(self.root, plan, self.root)
        review([base, pan, login, *paths], full_kms=True)
        for mode, case in zip(modes, paths, strict=True):
            others = [base, pan, login, *(p for p in paths if p != case)]
            for suite in direct:
                partial = dict(case, kms_suites=[s for s in direct if s != suite])
                with self.assertRaisesRegex(ValueError, f'{suite}/{mode}'):
                    review([*others, partial], full_kms=True)
            for pin in ('direct-queue-replay', 'direct-recreate'):
                partial = dict(case, required_probes=[p for p in case['required_probes'] if p != pin])
                with self.assertRaisesRegex(ValueError, mode):
                    review([*others, partial], full_kms=True)
        review([base, login])
        with self.assertRaisesRegex(ValueError, 'requires KMS cases'):
            review([login], full_kms=True)
        for suite in suites:
            partial = dict(base, kms_suites=[s for s in suites if s != suite])
            with self.assertRaisesRegex(ValueError, suite):
                review([partial, pan, login, *paths], full_kms=True)
        with self.assertRaisesRegex(ValueError, 'damage'):
            review([base, dict(pan, required_probes=['atomic']), login, *paths], full_kms=True)
        for change in [dict(components={'mesa': '27'}),
                       dict(probe_sha256=dict(pan['probe_sha256'], dumb='0'*64)),
                       dict(observer_sha256=dict(pan['observer_sha256'], **{'run-probes.py': '1'*64}))]:
            with self.assertRaisesRegex(ValueError, 'Missing KMS coverage'):
                review([base, dict(pan, **change), login, *paths], full_kms=True)
        with self.assertRaisesRegex(ValueError, 'Missing KMS coverage'):
            review([base, pan, login, *paths, dict(base, kernel='other'), dict(login, kernel='other')], full_kms=True)

    def test_resume_uses_verified_repetitions_and_paired_desktop(self):
        for name in tool['checks']['KMS_BINARIES']:
            (self.root / name).write_bytes(name.encode())
        stack = dict(self.case, standard_tokens=True, driver_uuid='d'*32, device_uuid='e'*32,
                     node_mask=1, min_runs=2)
        cases = prepare(self.root, [dict(stack, kms_suites=['channels', 'pan']),
                                    dict(stack, desktop_processes=['xfwm4'])], self.root)
        jobs = tool['schedule'](cases)
        original = json.dumps(jobs)
        rows = {}
        def add(name, suite=None, **changes):
            path = self.root / name
            path.mkdir()
            case = cases[0 if suite else 1]
            row = dict(case, instance=name, components={'mesa': '26'}, input_attached=True,
                       display_log_checked=True, loaded_modules_verified=True)
            if suite:
                (path / 'gpu-kms.json').touch()
                row['probes'] = dict(binaries=case['probe_sha256'], atomic=True, fb_lifetime=True,
                                     pending_chains=1, **{suite: True})
            row.update(changes)
            rows[path] = row
            return path

        def inspect(path, patterns, probes, linear):
            self.assertEqual(probes, 'probes' in rows[path])
            return rows[path]

        def pending(*paths):
            reader = tool['checks']['inspect_matrix_run']
            with patch.dict(reader.__globals__, inspect=inspect):
                return tool['remaining_jobs'](jobs, paths)

        a = add('a', 'channels')
        b = add('b', 'channels')
        c = add('c', 'pan')
        d = add('d', 'pan')
        first, second = add('first'), add('second')
        self.assertEqual(pending(a, b, c, first), [
            dict(case=cases[0], sessions=[dict(jobs[0]['sessions'][1], repetitions=1)]),
            dict(case=cases[1], sessions=[dict(stages=[], repetitions=1)])])
        self.assertEqual(pending(a, b, c, d, first, second), [])
        # Matching desktop pins with different recorded Mesa versions do not
        # witness these probe sessions. Requeue both suites on the new stack.
        other = [add(name, components={'mesa': '27'}) for name in ('other1', 'other2')]
        self.assertEqual(pending(a, b, c, d, *other), jobs[:1])
        self.assertEqual(pending(a, b, c, first, second, add('foreign', 'pan', node_mask=2)),
                         pending(a, b, c, first, second))
        with self.assertRaisesRegex(ValueError, 'Duplicate session'):
            pending(a, a)
        with self.assertRaisesRegex(ValueError, 'Missing live module'):
            pending(add('stale-driver', 'channels', loaded_modules_verified=False))
        with self.assertRaisesRegex(ValueError, 'Interactive window samples'):
            pending(add('inline', 'channels', diagnostic_interactive=True))
        for key, change in [('observer_sha256', {}), ('input_attached', False), ('display_log_checked', False)]:
            with self.assertRaisesRegex(ValueError, 'Invalid release evidence'):
                pending(add(key, **{key: change}))
        self.assertEqual(json.dumps(jobs), original)

    def test_adapter_selection_matches_complete_identity(self):
        select = tool['adapter_jobs']
        vk = dict(vendor_id=123, device_id=456, device_uuid=[10]*16, driver_uuid=[11]*16, node_mask=2)
        def report(**changes):
            return dict(schema_version=1, stage='windows_adapter_identity', status='matched',
                        selected_adapter=dict(display_path='display', vulkan=dict(vk, **changes)))
        case = dict(self.case, device_uuid='0a'*16, driver_uuid='0b'*16, node_mask=2)
        job = dict(case=case)
        jobs = [job, dict(case=self.case), dict(case=dict(case, kernel='other'))]
        self.assertEqual(select(jobs, report(), 'test'), [job])
        for change in [dict(vendor_id=1), dict(device_id=1), dict(node_mask=1),
                       dict(driver_uuid=[12]*16), dict(device_uuid=[12]*16),
                       dict(device_uuid=[0]*16), dict(node_mask=True), dict(device_id=False)]:
            with self.subTest(change=change), self.assertRaises(ValueError):
                select(jobs, report(**change), 'test')
        with self.assertRaises(ValueError):
            select(jobs, dict(report(), status='unavailable'), 'test')
        with self.assertRaises(ValueError):
            select(jobs, report(), 'missing')

    @patch('platform.release', return_value='test-microsoft-standard-WSL2')
    @patch('platform.system', return_value='Linux')
    def test_local_selection_checks_the_launcher_on_every_query(self, *_):
        launcher = self.root / 'wsld.exe'
        stack = dict(self.case, device_uuid='01'*16, driver_uuid='02'*16, node_mask=1,
                     kernel='test-microsoft-standard-WSL2')
        jobs = tool['schedule'](prepare(self.root, [stack]))
        vk = dict(vendor_id=123, device_id=456, device_uuid=[1]*16, driver_uuid=[2]*16, node_mask=1)
        report = dict(schema_version=1, stage='windows_adapter_identity', status='matched',
                      selected_adapter=dict(display_path='display', vulkan=vk))
        for replace_on in [None, 'display', 'vulkan', 'diagnose-adapter']:
            launcher.write_bytes(self.launcher)
            queries = []
            def inventory(cmd, **kwargs):
                if cmd[0] == 'wslpath':
                    return str(cmd[2])
                self.assertEqual(cmd[0], launcher.resolve())
                self.assertNotIn('VK_DRIVER_FILES', kwargs['env'])
                queries.append(cmd[2])
                if cmd[2] == replace_on:
                    launcher.write_bytes(b'replaced')
                if cmd[1] == '--internal-graphics-identity':
                    return json.dumps(cmd[2]).encode()
                self.assertEqual([json.loads(Path(p).read_text()) for p in cmd[3:]], ['display', 'vulkan'])
                return json.dumps(report).encode()
            with patch('subprocess.check_output', side_effect=inventory), patch.dict('os.environ', VK_DRIVER_FILES='test'):
                if replace_on:
                    with self.assertRaisesRegex(ValueError, 'Launcher changed'):
                        tool['local_wsl_jobs'](self.root, jobs)
                    self.assertEqual(queries[-1], replace_on)
                else:
                    self.assertEqual(tool['local_wsl_jobs'](self.root, jobs), jobs)
                    self.assertEqual(queries, ['display', 'vulkan', 'diagnose-adapter'])
