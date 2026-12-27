import importlib.util
import json
from pathlib import Path
from subprocess import CompletedProcess
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch


SCRIPT = Path(__file__).resolve().parents[1] / 'core' / 'guest' / 'browser-interop.py'
SPEC = importlib.util.spec_from_file_location('browser_interop', SCRIPT)
INTEROP = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(INTEROP)


class BrowserInteropTests(unittest.TestCase):
    def test_windows_checkout_creates_executable_linux_shebang(self):
        source = b'#!/usr/bin/env python3\r\nprint(1)\r\n'
        self.assertEqual(INTEROP.launcher_bytes(source, executable=True),
                         b'#!/usr/bin/python3 -I\nprint(1)\n')

    def test_combines_features_and_preserves_other_flags(self):
        self.assertEqual(INTEROP.browser_options([
            '--ozone-platform=wayland', '--enable-features=OverlayScrollbar',
            '--use-webgpu-adapter=opengles', '--force-webgpu-compat',
            '--enable-features=OverlayScrollbar,TouchpadOverscrollHistoryNavigation',
        ]), [
            '--ozone-platform=wayland',
            '--enable-features=OverlayScrollbar,TouchpadOverscrollHistoryNavigation,ForceEnableWebGpuInterop',
        ])

    def test_preserves_explicit_interop_disable(self):
        self.assertIsNone(INTEROP.browser_options([
            '--disable-features=SomeFeature,ForceEnableWebGpuInterop',
        ]))

    def test_refreshes_owned_desktop_entry_and_preserves_actions(self):
        with TemporaryDirectory() as directory:
            source = Path(directory) / 'system.desktop'
            destination = Path(directory) / 'user.desktop'
            source.write_text('[Desktop Entry]\nName=Chromium\nExec=chromium %U\n'
                              'DBusActivatable=true\n[Desktop Action Private]\n'
                              'Exec=chromium --incognito\n')
            destination.write_text('[Desktop Entry]\nName=Custom\n')
            INTEROP.override_entry(source, destination, lambda _: 'wsx')
            self.assertIn('Name=Custom', destination.read_text())
            destination.write_bytes(b'')
            INTEROP.override_entry(source, destination, lambda _: 'wsx')
            self.assertIn('Exec=wsx --desktop chromium %U', destination.read_text())
            INTEROP.override_entry(source, destination, lambda _: 'wsx-new')
            result = destination.read_text()
            self.assertIn('Exec=wsx-new --desktop chromium %U\n', result)
            self.assertIn('DBusActivatable=false\n', result)
            self.assertIn('Exec=wsx-new --desktop chromium --incognito\n', result)

    def test_firefox_preference_is_idempotent(self):
        with TemporaryDirectory() as directory:
            home = Path(directory)
            base = home / 'snap/firefox/common/.mozilla/firefox'
            profile = base / 'example.default'
            profile.mkdir(parents=True)
            (base / 'profiles.ini').write_text('[Profile0]\nDefault=1\nIsRelative=1\nPath=example.default\n')
            preferences = profile / 'user.js'
            preferences.write_text('user_pref("test.preference", true);\n')
            INTEROP.configure_firefox(home)
            INTEROP.configure_firefox(home)
            self.assertEqual(preferences.read_text(), 'user_pref("test.preference", true);\n'
                             'user_pref("dom.webgpu.enabled", true);\n')

    def test_refresh_uses_exported_snap_desktop_ids(self):
        with TemporaryDirectory() as directory:
            home = Path(directory)
            exports = home / 'snap-exports'
            exports.mkdir()
            apps = home / '.local/share/applications'
            apps.mkdir(parents=True)
            chromium = exports / 'chromium_chromium.desktop'
            stock = '[Desktop Entry]\nExec=/snap/bin/chromium %U\n'
            chromium.write_text(stock)
            override = apps / chromium.name
            INTEROP.override_entry(chromium, override, lambda _: 'wsx')
            store = exports / 'snap-store_snap-store.desktop'
            store.touch()
            user_entry = apps / store.name
            user_entry.write_text('[Desktop Entry]\nName=Custom Store\n')
            with (patch.object(INTEROP, 'SNAP_APPS', exports),
                  patch.object(INTEROP, 'APPLICATION_DIRS', (str(exports),)),
                  patch.dict('os.environ', {'XDG_DATA_DIRS': ''})):
                INTEROP.refresh_browser_entries(home / 'launch.py', home)
                INTEROP.refresh_browser_entries(home / 'launch.py', home)
            self.assertFalse(override.exists())
            self.assertEqual(chromium.read_text(), stock)
            self.assertEqual(user_entry.read_text(), '[Desktop Entry]\nName=Custom Store\n')

    def test_snap_launches_keep_package_graphics(self):
        with patch.object(INTEROP, 'active_wayland_session', return_value=True):
            for kind, browser in [('firefox', INTEROP.FIREFOX_SNAP),
                                  ('firefox', INTEROP.SEEDED_FIREFOX),
                                  ('chromium', INTEROP.CHROMIUM_SNAP)]:
                self.assertIsNone(INTEROP.adapted_launch(kind, browser, {}))

    def test_cachyos_firefox_adapts_packaged_menu_and_preserves_user_overrides(self):
        with TemporaryDirectory() as directory:
            home = Path(directory)
            source = home / 'firefox.desktop'
            source.write_text('[Desktop Entry]\nExec=/usr/lib/firefox/firefox %u\n')
            destination = home / '.local/share/applications/firefox.desktop'
            destination.parent.mkdir(parents=True)
            INTEROP.override_entry(source, destination, lambda _: 'wsx')
            with (patch.object(INTEROP, 'system_desktop_entries', return_value=[(source.name, source)]),
                  patch.object(INTEROP, 'cachyos_native_firefox', return_value=True)):
                INTEROP.refresh_browser_entries(home / 'launch.py', home)
                self.assertIn(INTEROP.MARKER, destination.read_text())
                self.assertIn('--desktop /usr/lib/firefox/firefox %u', destination.read_text())
                destination.write_text('[Desktop Entry]\nName=Custom Firefox\n')
                INTEROP.refresh_browser_entries(home / 'launch.py', home)
                self.assertIn('Name=Custom Firefox', destination.read_text())
            self.assertEqual(source.read_text(), '[Desktop Entry]\nExec=/usr/lib/firefox/firefox %u\n')

    def test_arch_webgpu_default_before_firefox_installation(self):
        with TemporaryDirectory() as directory:
            firefox = Path(directory) / 'firefox' / 'firefox'
            with patch.object(INTEROP, 'NATIVE_FIREFOX', firefox):
                INTEROP.configure_arch_firefox_default()
                INTEROP.configure_arch_firefox_default()
            preferences = firefox.parent / 'defaults/pref/wsx-webgpu.js'
            self.assertEqual(preferences.read_text(), 'pref("dom.webgpu.enabled", true);\n')
            self.assertEqual(preferences.stat().st_mode & 0o777, 0o644)

            custom = 'pref("dom.webgpu.enabled", false);\n'
            preferences.write_text(custom)
            with patch.object(INTEROP, 'NATIVE_FIREFOX', firefox):
                INTEROP.configure_arch_firefox_default()
            self.assertEqual(preferences.read_text(), custom)

    def test_arch_defaults_do_not_change_native_menu_selection(self):
        with TemporaryDirectory() as directory:
            profile = Path(directory) / 'profile.json'
            with (patch.object(INTEROP, 'GUEST_PROFILE', profile),
                  patch.object(INTEROP, 'cachyos_native_firefox', return_value=False)):
                for desktop, stack, expected in [('hyprland', 'arch-system', True),
                                                 ('plasma', 'arch-system', True),
                                                 ('mutter', 'ubuntu-system', False),
                                                 ('hyprland', 'other', False)]:
                    profile.write_text(json.dumps(dict(schema_version=1, implementation=desktop,
                                                       graphics_stack=stack)))
                    self.assertEqual(INTEROP.arch_firefox_defaults_supported(True), expected)
                    self.assertFalse(INTEROP.arch_firefox_defaults_supported(False))
                profile.write_text('invalid')
                self.assertFalse(INTEROP.arch_firefox_defaults_supported(True))
            with patch.object(INTEROP, 'cachyos_native_firefox', return_value=True):
                self.assertTrue(INTEROP.arch_firefox_defaults_supported(False))

    def test_firefox_default_skips_linked_installation(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'firefox').symlink_to(root)
            with patch.object(INTEROP, 'NATIVE_FIREFOX', root / 'firefox/firefox'):
                INTEROP.configure_arch_firefox_default()
            self.assertFalse((root / 'defaults').exists())

    def test_retire_only_wsx_snap_overrides(self):
        with TemporaryDirectory() as directory:
            home = Path(directory)
            store = home / 'snap/snap-store'
            manifest = store / '42/.config/vulkan/icd.d/wsx-virtio_icd.json'
            manifest.parent.mkdir(parents=True)
            init = home / '.chromium-browser.init'
            init.write_text('# User script')
            manifest.write_text(json.dumps({'ICD': {'library_path': '/custom.so'}}))
            INTEROP.retire_snap_overrides(home)
            self.assertTrue(manifest.exists() and init.exists())
            init.write_text(INTEROP.CHROMIUM_INIT_MARKER + 'old')
            driver = store / 'common/wsx-venus' / ('b' * 64) / 'libvulkan_virtio.so'
            manifest.write_text(json.dumps({'ICD': {'library_path': str(driver)}}))
            INTEROP.retire_snap_overrides(home)
            self.assertFalse(init.exists())
            self.assertFalse(manifest.exists())

    def test_uses_venus_for_native_firefox_but_not_unrecognized_wrappers(self):
        for command in ('/usr/lib/wsx/launch-seeded-firefox', '/snap/bin/firefox'):
            self.assertEqual(INTEROP.desktop_exec(f'{command} %U'), ('firefox', [command, '%U'], {}))
        with TemporaryDirectory() as directory:
            base = Path(directory)
            browser = base / 'firefox'
            browser.write_text('#!/bin/sh\nexec /snap/bin/firefox "$@"\n')
            system = base / 'system-icd.json'
            system.write_text(json.dumps({'ICD': {'library_path': 'libvulkan_virtio.so'}}))
            with (patch.object(INTEROP, '__file__', str(base / 'launch.py')),
                  patch.object(INTEROP, 'active_wayland_session', return_value=True),
                  patch.object(INTEROP, 'SYSTEM_VENUS_ICD', system),
                  patch.object(INTEROP, 'loadable', side_effect=AssertionError)):
                self.assertIsNone(INTEROP.adapted_launch('firefox', browser, {}))
                browser.write_text('#!/bin/sh\nexec /opt/firefox/firefox "$@"\n')
                self.assertIsNone(INTEROP.adapted_launch(
                    'firefox', browser, {'LIBGL_ALWAYS_SOFTWARE': '1'}))
                self.assertEqual(INTEROP.adapted_launch('firefox', browser, {}), (
                    browser, [], {'VK_DRIVER_FILES': str(system),
                                  'MESA_LOADER_DRIVER_OVERRIDE': 'zink', 'GALLIUM_DRIVER': 'zink'}))
                for key in ('VK_DRIVER_FILES', 'VK_ICD_FILENAMES'):
                    _, _, env = INTEROP.adapted_launch('firefox', browser, {key: '/custom.json'})
                    self.assertEqual(env[key], '/custom.json')
                    if key == 'VK_ICD_FILENAMES':
                        self.assertNotIn('VK_DRIVER_FILES', env)
                old = Path.home() / '.local/share/wsx/browser-interop' / ('a' * 64) / 'virtio_icd.json'
                for key in INTEROP.ICD_SELECTORS:
                    _, _, env = INTEROP.adapted_launch('firefox', browser, {key: str(old)})
                    self.assertEqual(env['VK_DRIVER_FILES'], str(system))
                    self.assertNotIn('VK_ICD_FILENAMES', env)
                system.unlink()
                self.assertNotIn('VK_DRIVER_FILES', INTEROP.adapted_launch('firefox', browser, {})[2])

    def test_stock_manifest_upgrade_skips_invalid_or_incompatible_candidates(self):
        with TemporaryDirectory() as directory:
            home = Path(directory)
            plain = home / 'virtio_icd.json'
            qualified = home / 'virtio_icd.x86_64.json'
            soname = 'libvulkan_virtio.so'
            library = '/usr/lib/' + soname
            (home / 'virtio_icd.i686.json').write_text(json.dumps({'ICD': {'library_path': soname}}))
            with patch.object(INTEROP, 'SYSTEM_VENUS_ICD', plain):
                self.assertIsNone(INTEROP.system_venus())
                qualified.write_text(json.dumps({'ICD': {'library_path': library, 'library_arch': '64'}}))
                self.assertEqual(INTEROP.system_venus(), (qualified, library))
                for bad in ('{', 'null', '{"ICD":[]}', '{"ICD":{"library_path":"/tmp/libvulkan_virtio.so"}}',
                            '{"ICD":{"library_path":"libvulkan_virtio.so","library_arch":"32"}}'):
                    plain.write_text(bad)
                    self.assertEqual(INTEROP.system_venus(), (qualified, library))
                plain.write_text(json.dumps({'ICD': {'library_path': soname, 'api_version': '1.4.363'}}))
                self.assertEqual(INTEROP.system_venus(), (plain, soname))

    def test_native_chromium_keeps_session_icd_with_bundle_present(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'virtio_icd.json').touch()
            browser = root / 'chromium'
            browser.touch()
            base = {'VK_DRIVER_FILES': '/session/virtio_icd.json', 'XDG_CONFIG_HOME': directory}
            with (patch.object(INTEROP, '__file__', str(root / 'launch.py')),
                  patch.object(INTEROP, 'active_wayland_session', return_value=True),
                  patch.object(INTEROP.subprocess, 'run',
                               return_value=CompletedProcess([], 0, 'Chromium 160.0'))):
                for kind in ('chrome', 'chromium'):
                    _, flags, env = INTEROP.adapted_launch(kind, browser, base)
                    self.assertEqual(env, base)
                    self.assertIn('--enable-features=ForceEnableWebGpuInterop', flags)

    def test_plasma_chromium_159_uses_zink_without_changing_other_sessions(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            browser = root / 'chromium'
            browser.touch()
            profile = root / 'profile.json'
            profile.write_text('{"implementation":"plasma","graphics_stack":"arch-system"}')
            base = {'VK_DRIVER_FILES': str(INTEROP.SYSTEM_VENUS_ICD), 'GALLIUM_DRIVER': 'zink',
                    'XDG_CONFIG_HOME': directory}
            instance = '12345678-1234-1234-1234-123456789abc'
            (root / 'instance').write_text(instance)
            layer = root / f'wsx-browser-{instance}'
            layer.mkdir()
            with (patch.object(INTEROP, '__file__', str(root / 'launch.py')),
                  patch.object(INTEROP, 'SESSION_ROOT', root),
                  patch.object(INTEROP, 'GUEST_PROFILE', profile),
                  patch.object(INTEROP, 'active_wayland_session', return_value=True),
                  patch.object(INTEROP.subprocess, 'run',
                               return_value=CompletedProcess([], 0, 'Chromium 159.0')) as version):
                def launch(env=base, args=()):
                    return INTEROP.adapted_launch('chromium', browser, env, args)
                _, flags, env = launch()
                self.assertEqual(env, base)
                self.assertIn('--use-webgpu-adapter=opengles', flags)
                self.assertIn('--force-webgpu-compat', flags)
                self.assertIn('--enable-features=ForceEnableWebGpuInterop', flags)
                (layer / 'browser.so').touch()
                (layer / 'browser.json').touch()
                _, flags, env = launch(args=['--enable-features=Existing'])
                self.assertEqual(flags, ['--enable-features=Existing,Vulkan,VulkanFromANGLE,DefaultANGLEVulkan'])
                self.assertEqual(env['VK_ADD_LAYER_PATH'], str(layer))
                self.assertEqual(env['VK_INSTANCE_LAYERS'], 'VK_LAYER_WSX_browser')
                self.assertNotIn('VK_INSTANCE_LAYERS', base)
                for arg in ['--disable-gpu', '--use-angle=gl', '--disable-features=Vulkan']:
                    self.assertNotIn('VK_INSTANCE_LAYERS', launch(args=[arg])[2])
                self.assertEqual(launch(dict(base, VK_INSTANCE_LAYERS='custom'))[2]['VK_INSTANCE_LAYERS'], 'custom')
                self.assertIsNone(launch(args=['--use-webgpu-adapter=vulkan']))
                self.assertNotIn('--force-webgpu-compat', launch(args=['--use-angle=gl'])[1])
                self.assertNotIn('--force-webgpu-compat', launch(dict(base, VK_DRIVER_FILES='/custom'))[1])
                profile.write_text('{"implementation":"hyprland","graphics_stack":"arch-system"}')
                self.assertNotIn('VK_INSTANCE_LAYERS', launch()[2])
                profile.write_text('{"implementation":"plasma","graphics_stack":"arch-system"}')
                version.return_value = CompletedProcess([], 0, 'Chromium 160.0')
                self.assertNotIn('VK_INSTANCE_LAYERS', launch()[2])

    def test_omarchy_chrome_entry_and_actions_use_one_executable(self):
        with TemporaryDirectory() as directory:
            source = Path(directory) / 'system.desktop'
            destination = Path(directory) / 'user.desktop'
            shim = '/home/guest/.local/share/wsx/browser-interop/hash/wsx-omarchy-chrome'
            source.write_text('[Desktop Entry]\nExec=/usr/bin/google-chrome-stable %U\n'
                              '[Desktop Action NewWindow]\nExec=/usr/bin/google-chrome-stable\n'
                              '[Desktop Action Private]\nExec=/usr/bin/google-chrome-stable --incognito\n')
            INTEROP.override_entry(source, destination, lambda _: shim)
            commands = [line[5:] for line in destination.read_text().splitlines()
                        if line.startswith('Exec=')]
            self.assertEqual(commands, [f'{shim} --desktop /usr/bin/google-chrome-stable %U',
                                        f'{shim} --desktop /usr/bin/google-chrome-stable',
                                        f'{shim} --desktop /usr/bin/google-chrome-stable --incognito'])

    def test_stock_omarchy_chrome_keeps_native_entry_and_gpu_defaults(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            home = root / 'home'
            entry = home / '.local/share/applications/google-chrome.desktop'
            entry.parent.mkdir(parents=True)
            entry.write_text('[Desktop Entry]\nX-WSX-Browser-Interop=true\n')
            stock = root / 'google-chrome.desktop'
            wrapper = root / 'google-chrome-stable'
            wrapper.write_text('# Reads chrome-flags.conf\n')
            stock.write_text(f'[Desktop Entry]\nExec={wrapper} %U\n')
            flags = home / '.config/chrome-flags.conf'
            flags.parent.mkdir()
            flags.write_text('--enable-features=Existing\n--proxy-server=127.0.0.1:10808\n')
            with patch.object(INTEROP, 'OMARCHY_BROWSER', wrapper), \
                 patch.object(INTEROP, 'OMARCHY_CHROME_ENTRY', stock), \
                 patch.object(INTEROP, 'OMARCHY_CHROME_WRAPPER', wrapper), \
                 patch.object(INTEROP.subprocess, 'run'):
                INTEROP.configure_stock_omarchy_chrome(home)
                self.assertEqual(entry.resolve(), stock)
                self.assertIn('--enable-features=Existing,ForceEnableWebGpuInterop\n', flags.read_text())
                self.assertIn('--proxy-server=127.0.0.1:10808\n', flags.read_text())
                settings = home / '.config/environment.d/95-wsx-venus.conf'
                self.assertFalse(settings.exists())
                prewarm = home / '.config/systemd/user/omarchy-browser-prewarm.service.d/95-wsx-venus.conf'
                self.assertFalse(prewarm.exists())

    def test_migrate_only_managed_omarchy_driver(self):
        with TemporaryDirectory() as directory:
            home = Path(directory)
            old = home / '.local/share/wsx/browser-interop' / ('a' * 64) / 'virtio_icd.json'
            settings = home / '.config/environment.d/95-wsx-venus.conf'
            prewarm = home / '.config/systemd/user/omarchy-browser-prewarm.service.d/95-wsx-venus.conf'
            settings.parent.mkdir(parents=True)
            prewarm.parent.mkdir(parents=True)
            prewarm.write_text(INTEROP.UNIT_MARKER + '[Service]\n')
            custom = 'WSX_VENUS_SMALL_UPLOAD_REUSE=0\nCUSTOM=1\n'
            settings.write_text(f'VK_DRIVER_FILES={old}\nWSX_VENUS_OPAQUE_SEMAPHORE=1\n' + custom)
            with (patch.object(INTEROP, 'SYSTEM_VENUS_ICD', home / 'system.json'),
                  patch.object(INTEROP, 'run_user_systemctl', return_value=f'VK_DRIVER_FILES={old}') as ctl):
                INTEROP.retire_omarchy_overrides(home)
                ctl.assert_called_with(home, ['unset-environment', 'VK_DRIVER_FILES'])
                self.assertEqual(settings.read_text(), custom)
                self.assertFalse(prewarm.exists())
                qualified = home / 'virtio_icd.x86_64.json'
                qualified.write_text(json.dumps({'ICD': {'library_path': 'libvulkan_virtio.so'}}))
                settings.write_text(f'VK_DRIVER_FILES={old}\n')
                INTEROP.retire_omarchy_overrides(home)
                ctl.assert_called_with(home, ['set-environment', f'VK_DRIVER_FILES={qualified}'])
                settings.write_text(f'VK_DRIVER_FILES={old}\nVK_ICD_FILENAMES=/custom.json\n')
                ctl.return_value = settings.read_text()
                INTEROP.retire_omarchy_overrides(home)
                ctl.assert_called_with(home, ['unset-environment', 'VK_DRIVER_FILES'])
                self.assertEqual(settings.read_text(), 'VK_ICD_FILENAMES=/custom.json\n')
                prewarm.write_text('[Service]\n')
                settings.write_text('VK_DRIVER_FILES=/custom.json\n')
                ctl.reset_mock()
                INTEROP.retire_omarchy_overrides(home)
                ctl.assert_not_called()
                self.assertEqual(settings.read_text(), 'VK_DRIVER_FILES=/custom.json\n')
                self.assertTrue(prewarm.exists())

    def test_preserves_snap_command_and_field_codes(self):
        with TemporaryDirectory() as directory:
            source = Path(directory) / 'chromium_chromium.desktop'
            destination = Path(directory) / 'user.desktop'
            command = ('env BAMF_DESKTOP_FILE_HINT=/var/lib/snapd/desktop/applications/chromium.desktop '
                       '/snap/bin/chromium "--profile-directory=Profile 2" %U')
            source.write_text(f'[Desktop Entry]\nName=Chromium\nExec={command}\n')
            self.assertTrue(INTEROP.override_entry(source, destination, lambda _: 'wsx'))
            self.assertIn(f'Exec=wsx --desktop {command}', destination.read_text())
            self.assertEqual(INTEROP.desktop_exec(command), (
                'chromium', ['/snap/bin/chromium', '--profile-directory=Profile 2', '%U'],
                {'BAMF_DESKTOP_FILE_HINT': '/var/lib/snapd/desktop/applications/chromium.desktop'},
            ))

    def test_leaves_unsupported_launch_commands_alone(self):
        with TemporaryDirectory() as directory:
            source = Path(directory) / 'org.chromium.Chromium.desktop'
            destination = Path(directory) / 'user.desktop'
            source.write_text('[Desktop Entry]\nExec=/usr/bin/flatpak run org.chromium.Chromium %U\n')
            self.assertFalse(INTEROP.override_entry(source, destination, lambda _: 'wsx'))
            self.assertFalse(destination.exists())

    def test_removes_only_the_old_wsx_owned_browser_entries(self):
        with TemporaryDirectory() as directory:
            apps = Path(directory)
            old = apps / 'wsx-chrome-vulkan.desktop'
            custom = apps / 'wsx-chromium-vulkan.desktop'
            original = apps / 'google-chrome.desktop'
            INTEROP.write_entry(old, '[Desktop Entry]\nName=Old Chrome entry\n')
            INTEROP.write_entry(original, '[Desktop Entry]\nName=Google Chrome\n')
            custom.write_text('[Desktop Entry]\nName=Custom\n')
            INTEROP.remove_legacy_entries(apps)
            self.assertFalse(old.exists())
            self.assertTrue(original.exists())
            self.assertTrue(custom.exists())


if __name__ == '__main__':
    unittest.main()
