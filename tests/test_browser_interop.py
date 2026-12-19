import importlib.util
import json
from pathlib import Path
from subprocess import CompletedProcess, check_output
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

    def test_chromium_snap_hook_scopes_venus_to_the_admitted_wayland_session(self):
        with TemporaryDirectory() as directory:
            home = Path(directory)
            runtime = home / 'runtime'
            runtime.mkdir()
            for component in INTEROP.COMPONENTS:
                (runtime / component).write_text(component)
            (runtime / 'instance').write_text('test-instance')
            executable = home / 'chromium'
            executable.touch()
            hook = home / '.chromium-browser.init'
            with patch.object(INTEROP, 'CHROMIUM_SNAP', executable):
                INTEROP.configure_chromium_snap(runtime, home)
                payload = hook.read_bytes()
                INTEROP.configure_chromium_snap(runtime, home)
                self.assertEqual(hook.read_bytes(), payload)
                command = ['/bin/sh', '-c',
                           '. "$1"; printf "%s\\n" "$CHROMIUM_FLAGS" "${VK_DRIVER_FILES:-}" '
                           '"${WSX_VENUS_SMALL_UPLOAD_REUSE:-}" "${WSX_VENUS_MERGE_SUBMIT_ACK:-}"',
                           'test', str(hook)]
                env = {'CHROMIUM_FLAGS': '--gtk-version=3', 'WAYLAND_DISPLAY': 'wayland-0',
                       'SNAP_VERSION': '159.0', 'WSX_DESKTOP_INSTANCE': 'test-instance'}
                result = check_output(command, env=env, text=True)
                self.assertIn('--enable-features=ForceEnableWebGpuInterop', result)
                self.assertIn(str(home / 'snap/chromium/common/wsx-venus/runtime/virtio_icd.json'), result)
                self.assertEqual(result.splitlines()[-2:], ['1', '1'])
                opted_out = check_output(command, env={**env, 'WSX_VENUS_SMALL_UPLOAD_REUSE': '0'},
                                         text=True)
                self.assertEqual(opted_out.splitlines()[-2:], ['0', '1'])
                for overrides in ({'WSX_DESKTOP_INSTANCE': 'another'}, {'SNAP_VERSION': '157.0'},
                                  {'WAYLAND_DISPLAY': ''}):
                    self.assertEqual(check_output(command, env={**env, **overrides}, text=True),
                                     '--gtk-version=3\n\n\n\n')
                hook.write_text('CHROMIUM_FLAGS=--incognito\n')
                INTEROP.configure_chromium_snap(runtime, home)
                self.assertEqual(hook.read_text(), 'CHROMIUM_FLAGS=--incognito\n')

    def test_cachyos_stock_firefox_preserves_native_menu_and_user_overrides(self):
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
                self.assertFalse(destination.exists())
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

    def test_snap_store_discovers_wsx_venus_without_a_desktop_override(self):
        with TemporaryDirectory() as directory:
            home = Path(directory)
            snap = home / 'installed/1447'
            snap.mkdir(parents=True)
            current = snap.parent / 'current'
            current.symlink_to(snap.name)
            runtime = home / 'runtime'
            runtime.mkdir()
            for component in INTEROP.COMPONENTS:
                (runtime / component).write_bytes(b'Staged graphics component')
            (runtime / 'virtio_icd.json').write_text(
                '{"ICD":{"library_path":"./libvulkan_virtio.so"}}')
            with patch.object(INTEROP, 'SNAP_STORE', current):
                INTEROP.configure_snap_store_venus(runtime, home)
                INTEROP.configure_snap_store_venus(runtime, home)
            config = home / 'snap/snap-store/1447/.config/vulkan/icd.d/wsx-virtio_icd.json'
            library = Path(json.loads(config.read_text())['ICD']['library_path'])
            self.assertEqual(library, home / 'snap/snap-store/common/wsx-venus/runtime/libvulkan_virtio.so')
            self.assertEqual(library.read_bytes(), b'Staged graphics component')
            self.assertFalse((home / '.local/share/applications').exists())

    def test_uses_venus_for_native_firefox_but_not_unrecognized_wrappers(self):
        for command in ('/usr/lib/wsx/launch-seeded-firefox', '/snap/bin/firefox'):
            self.assertEqual(INTEROP.desktop_exec(f'{command} %U'), ('firefox', [command, '%U'], {}))
        with TemporaryDirectory() as directory:
            base = Path(directory)
            browser = base / 'firefox'
            browser.write_text('#!/bin/sh\nexec /snap/bin/firefox "$@"\n')
            (base / 'virtio_icd.json').touch()
            with (patch.object(INTEROP, '__file__', str(base / 'launch.py')),
                  patch.object(INTEROP, 'active_wayland_session', return_value=True),
                  patch.object(INTEROP, 'loadable', return_value=True)):
                self.assertIsNone(INTEROP.adapted_launch('firefox', browser, {}))
                browser.write_text('#!/bin/sh\nexec /opt/firefox/firefox "$@"\n')
                self.assertIsNone(INTEROP.adapted_launch(
                    'firefox', browser, {'LIBGL_ALWAYS_SOFTWARE': '1'}))
                self.assertEqual(INTEROP.adapted_launch('firefox', browser, {}), (
                    browser, [], {'VK_DRIVER_FILES': str(base / 'virtio_icd.json'),
                                  'MESA_LOADER_DRIVER_OVERRIDE': 'zink', 'GALLIUM_DRIVER': 'zink'}))

    def test_firefox_snap_checks_provider_version_and_connection(self):
        with TemporaryDirectory() as directory:
            metadata = Path(directory) / 'snap.yaml'
            with (patch.object(INTEROP, 'SNAP_MESA_2604', metadata),
                  patch.object(INTEROP.subprocess, 'run') as run):
                metadata.write_text('version: 26.0.3-snap278\n')
                self.assertFalse(INTEROP.firefox_snap_supports_venus())
                run.assert_not_called()
                metadata.write_text("version: '26.2.4-snap284'\n")
                run.return_value = CompletedProcess([], 0, 'content firefox:gpu-2604 - -\n')
                self.assertFalse(INTEROP.firefox_snap_supports_venus())
                run.return_value = CompletedProcess([], 0,
                    'content[gpu-2604] firefox:gpu-2604 mesa-2604:gpu-2604 -\n')
                self.assertTrue(INTEROP.firefox_snap_supports_venus())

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
                INTEROP.configure_stock_omarchy_chrome(root, home)
                self.assertEqual(entry.resolve(), stock)
                self.assertIn('--enable-features=Existing,ForceEnableWebGpuInterop\n', flags.read_text())
                self.assertIn('--proxy-server=127.0.0.1:10808\n', flags.read_text())
                settings = home / '.config/environment.d/95-wsx-venus.conf'
                text = settings.read_text()
                self.assertIn('WSX_VENUS_DEPENDENCY_ADMISSION=1\n', text)
                self.assertIn(f'VK_DRIVER_FILES={root}/virtio_icd.json\n', text)
                settings.write_text(text.replace('WSX_VENUS_SMALL_UPLOAD_REUSE=1',
                                                 'WSX_VENUS_SMALL_UPLOAD_REUSE=0'))
                INTEROP.configure_stock_omarchy_chrome(root, home)
                self.assertIn('WSX_VENUS_SMALL_UPLOAD_REUSE=0\n', settings.read_text())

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
