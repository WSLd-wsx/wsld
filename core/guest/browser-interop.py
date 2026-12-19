#!/usr/bin/env python3
"""Stage a WSX Venus ICD and adapt browser desktop launches."""
import configparser
import hashlib
import json
import os
from pathlib import Path
import pwd
import re
import shlex
import shutil
import subprocess
import sys
from tempfile import NamedTemporaryFile

CHROME_WRAPPER = Path('/opt/google/chrome/google-chrome')
CHROMIUM_SNAP = Path('/snap/bin/chromium')
FIREFOX_SNAP = Path('/snap/bin/firefox')
GUEST_PROFILE = Path('/usr/lib/wsx/guest-profile.json')
NATIVE_FIREFOX = Path('/usr/lib/firefox/firefox')
SYSTEM_VENUS_ICD = Path('/usr/share/vulkan/icd.d/virtio_icd.json')
SEEDED_FIREFOX = Path('/usr/lib/wsx/launch-seeded-firefox')
SNAP_STORE = Path('/snap/snap-store/current')
SNAP_MESA_2604 = Path('/snap/mesa-2604/current/meta/snap.yaml')
OMARCHY_BROWSER = Path('/usr/bin/omarchy-cmd-default-browser')
OMARCHY_CHROME_LAUNCHER = 'wsx-omarchy-chrome'
OMARCHY_CHROME_ENTRY = Path('/usr/share/applications/google-chrome.desktop')
OMARCHY_CHROME_WRAPPER = Path('/usr/bin/google-chrome-stable')
FEATURE = 'ForceEnableWebGpuInterop'
CHROMIUM_INTEROP_MAJOR = 158
VENUS_INTEROP = {
    'WSX_VENUS_OPAQUE_SEMAPHORE': '1',
    'WSX_VENUS_PROBE_OPTIMAL_OPAQUE_IMAGE': '1',
    'WSX_VENUS_PROBE_CANVAS_ALIAS': '1',
    'WSX_VENUS_PROBE_ZINK_CANVAS': '1',
}
CHROMIUM_VENUS_DEFAULTS = {
    'WSX_VENUS_MERGE_SUBMIT_ACK': '1',
    'WSX_VENUS_SMALL_UPLOAD_REUSE': '1',
}
OMARCHY_VENUS_DEFAULTS = {
    **VENUS_INTEROP,
    **CHROMIUM_VENUS_DEFAULTS,
    'WSX_VENUS_DMA_BUF_REUSE': '1',
    'WSX_VENUS_DEPENDENCY_ADMISSION': '1',
    'WSX_VENUS_ASYNC_SYNC_FILE_EXPORT': '1',
}
CHROMIUM_INIT_MARKER = '# Managed by WSX Chromium Snap interop\n'
COMPONENTS = ('libvulkan_virtio.so', 'virtio_icd.json')
MARKER = 'X-WSX-Browser-Interop=true'
SNAP_APPS = Path('/var/lib/snapd/desktop/applications')
APPLICATION_DIRS = ('/usr/local/share/applications', '/usr/share/applications', str(SNAP_APPS))
REFRESH_UNIT = 'wsx-browser-interop-refresh'
UNIT_MARKER = '# Managed by WSX browser interop\n'
BROWSERS = {
    'chrome': ('google-chrome-stable', 'google-chrome'),
    'chromium': ('chromium', 'chromium-browser'),
    'firefox': ('firefox', 'firefox-esr'),
}


def replace(path, data, mode=0o600):
    with NamedTemporaryFile(dir=path.parent, delete=False) as stream:
        temporary = Path(stream.name)
        try:
            os.fchmod(stream.fileno(), mode)
            stream.write(data)
            stream.close()
            temporary.replace(path)
        finally:
            temporary.unlink(missing_ok=True)


def launcher_bytes(source, executable=False):
    # Windows checkouts can embed CRLF, which Linux rejects in a shebang.
    source = source.replace(b'\r\n', b'\n')
    if executable:
        return source.replace(b'#!/usr/bin/env python3\n', b'#!/usr/bin/python3 -I\n', 1)
    return source


def digest(data):
    return hashlib.sha256(data).hexdigest()


def write_entry(path, content):
    if path.is_symlink():
        return
    try:
        existing = path.read_bytes()
    except FileNotFoundError:
        existing = b''
    if existing and MARKER.encode() not in existing.splitlines():
        return
    payload = content.replace('[Desktop Entry]\n', f'[Desktop Entry]\n{MARKER}\n', 1).encode()
    if existing != payload:
        replace(path, payload)


def desktop_command(argv):
    """Recognize native browsers and the supported Snap launch command."""
    env = {}
    if argv and argv[0] in ('env', '/usr/bin/env', '/bin/env'):
        argv = argv[1:]
        while argv and re.match(r'^[A-Za-z_][A-Za-z0-9_]*=', argv[0]):
            key, value = argv[0].split('=', 1)
            env[key] = value
            argv = argv[1:]
    if not argv:
        return None
    executable = Path(argv[0])
    if executable == SEEDED_FIREFOX:
        return 'firefox', argv, env
    kind = next((kind for kind, names in BROWSERS.items() if executable.name in names), None)
    if kind:
        return kind, argv, env
    return None


def desktop_exec(value):
    try:
        return desktop_command(shlex.split(value))
    except ValueError:
        return None


def override_entry(source, destination, launcher=None):
    if not source.is_file():
        return False
    content = source.read_text()
    if launcher is not None:
        group = ''
        main = False
        lines = []
        for line in content.splitlines():
            if line.startswith('['):
                group = line
            if line.startswith('Exec=') and (group == '[Desktop Entry]' or group.startswith('[Desktop Action ')):
                value = line[5:]
                match = desktop_exec(value)
                if match:
                    kind = match[0]
                    line = f'Exec={launcher(kind)} --desktop {value}'
                    main |= group == '[Desktop Entry]'
            elif line == 'DBusActivatable=true' and group == '[Desktop Entry]':
                line = 'DBusActivatable=false'
            lines.append(line)
        if not main:
            return False
        content = '\n'.join(lines) + '\n'
    write_entry(destination, content)
    return True


def system_desktop_entries():
    # Desktop IDs are relative paths with slashes replaced by dashes.
    directories = [Path(directory) / 'applications'
                   for directory in os.environ.get('XDG_DATA_DIRS', '').split(':') if directory]
    directories.extend(map(Path, APPLICATION_DIRS))
    seen = set()
    for base in directories:
        if not base.is_absolute() or not base.is_dir():
            continue
        for entry in sorted(base.rglob('*.desktop')):
            ident = entry.relative_to(base).as_posix().replace('/', '-')
            if ident not in seen:
                seen.add(ident)
                yield ident, entry


def remove_legacy_entries(apps):
    for kind in BROWSERS:
        path = apps / f'wsx-{kind}-vulkan.desktop'
        if not path.is_symlink() and path.is_file() and MARKER in path.read_text().splitlines():
            path.unlink(missing_ok=True)


def preserve_snap_entries(apps):
    snap_ids = {entry.name for entry in SNAP_APPS.glob('*.desktop')}
    for ident in snap_ids:
        path = apps / ident
        try:
            if not path.is_symlink() and MARKER.encode() in path.read_bytes().splitlines():
                path.unlink(missing_ok=True)
        except OSError:
            continue
    return snap_ids


def configure_firefox(home):
    base = home / 'snap/firefox/common/.mozilla/firefox'
    profiles = configparser.ConfigParser(interpolation=None)
    if not profiles.read(base / 'profiles.ini'):
        return
    for profile in profiles.values():
        if profile.get('Default') != '1' or profile.get('IsRelative') != '1' or not profile.get('Path'):
            continue
        directory = (base / profile['Path']).resolve()
        if not directory.is_relative_to(base.resolve()) or not directory.is_dir():
            continue
        enable_firefox_webgpu(directory)


def enable_firefox_webgpu(directory):
    user_preferences = directory / 'user.js'
    existing = b''
    for path in (user_preferences, directory / 'prefs.js'):
        if path.is_symlink():
            return
        try:
            data = path.read_bytes()
        except FileNotFoundError:
            continue
        if re.search(rb'^\s*user_pref\s*\(\s*["\x27]dom\.webgpu\.enabled["\x27]', data, re.MULTILINE):
            return
        if path == user_preferences:
            existing = data
    replace(user_preferences, existing.rstrip(b'\n') + (b'\n' if existing else b'')
            + b'user_pref("dom.webgpu.enabled", true);\n')


def arch_firefox_defaults_supported(staged_venus):
    # Older Plasma images may not advertise their graphics stack.
    if cachyos_native_firefox():
        return True
    if not staged_venus:
        return False
    try:
        profile = json.loads(GUEST_PROFILE.read_bytes())
    except (OSError, ValueError):
        return False
    return (isinstance(profile, dict) and profile.get('schema_version') == 1
            and profile.get('graphics_stack') == 'arch-system'
            and profile.get('implementation') in ('plasma', 'hyprland'))


def configure_arch_firefox_default():
    # Stage before package installation too: the menu watcher runs unprivileged.
    # A Firefox default leaves explicit user preferences and policies in control.
    directory = NATIVE_FIREFOX.parent
    for path in (directory, directory / 'defaults', directory / 'defaults/pref'):
        if path.is_symlink():
            return
        path.mkdir(mode=0o755, exist_ok=True)
    preference = directory / 'defaults/pref/wsx-webgpu.js'
    if preference.is_symlink() or preference.exists():
        return
    replace(preference, b'pref("dom.webgpu.enabled", true);\n', 0o644)


def find_browser(kind):
    if kind == 'chromium' and os.access(CHROMIUM_SNAP, os.X_OK):
        return CHROMIUM_SNAP
    return next((Path('/usr/bin') / name for name in BROWSERS[kind]
                 if os.access(Path('/usr/bin') / name, os.X_OK)), None)


def loadable(path):
    try:
        return subprocess.run(
            ['/usr/bin/python3', '-I', '-c', 'import ctypes,sys; ctypes.CDLL(sys.argv[1])', path],
            env={'PATH': '/usr/bin'}, stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL, timeout=5).returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        return False


def configure_stock_omarchy_chrome(directory, home):
    if not OMARCHY_BROWSER.is_file() or not OMARCHY_CHROME_ENTRY.is_file():
        return
    entry = home / '.local/share/applications' / OMARCHY_CHROME_ENTRY.name
    flags = home / '.config/chrome-flags.conf'
    settings = home / '.config/environment.d/95-wsx-venus.conf'
    if (flags.is_symlink() or settings.is_symlink()
            or entry.is_symlink() and entry.resolve() != OMARCHY_CHROME_ENTRY
            or not entry.is_symlink() and entry.exists() and MARKER not in entry.read_text().splitlines()):
        return
    stock = configparser.ConfigParser(interpolation=None, strict=False)
    stock.read(OMARCHY_CHROME_ENTRY)
    command = desktop_exec(stock.get('Desktop Entry', 'Exec', fallback=''))
    if (not OMARCHY_CHROME_WRAPPER.is_file()
            or b'chrome-flags.conf' not in OMARCHY_CHROME_WRAPPER.read_bytes()
            or not command or command[1][0] != str(OMARCHY_CHROME_WRAPPER)):
        return
    rows = flags.read_text().splitlines() if flags.exists() else []
    arguments = ' '.join(row for row in rows if not row.startswith('#')).split()
    chromium_flags = browser_options(arguments)
    if (not chromium_flags
            or any(flag.split('=', 1)[0] in ('--use-webgpu-adapter', '--force-webgpu-compat')
                   for flag in arguments)
            or any(flag.startswith('--ozone-platform=') and flag != '--ozone-platform=wayland'
                   for flag in arguments)):
        return
    feature_rows = [index for index, row in enumerate(rows) if row.startswith('--enable-features=')]
    if feature_rows:
        rows[feature_rows[-1]] = chromium_flags[-1]
    else:
        rows.append(chromium_flags[-1])
    if not any(flag.startswith('--ozone-platform=') for flag in arguments):
        rows.append('--ozone-platform=wayland')
    icd = directory / 'virtio_icd.json'
    if not re.fullmatch(r'/[a-zA-Z0-9_./-]+', str(icd)):
        return
    defaults = dict(OMARCHY_VENUS_DEFAULTS)
    if settings.exists():
        for row in settings.read_text().splitlines():
            name, _, value = row.partition('=')
            if name in defaults and value in ('0', '1'):
                defaults[name] = value
            elif name != 'VK_DRIVER_FILES' and row and not row.startswith('#'):
                return
    assignments = [f'VK_DRIVER_FILES={icd}', *(f'{name}={value}' for name, value in defaults.items())]
    settings.parent.mkdir(parents=True, exist_ok=True)
    flags.parent.mkdir(parents=True, exist_ok=True)
    replace(settings, ('\n'.join(assignments) + '\n').encode())
    replace(flags, ('\n'.join(rows) + '\n').encode())
    if not entry.is_symlink():
        # The symlink always resolves to the package's current desktop entry.
        pending = entry.with_name('.wsx-stock-google-chrome.desktop')
        if not pending.exists() and not pending.is_symlink():
            pending.symlink_to(OMARCHY_CHROME_ENTRY)
            pending.replace(entry)
    runtime = Path(f'/run/user/{os.getuid()}')
    bus = runtime / 'bus'
    if bus.is_socket():
        env = dict(os.environ, HOME=str(home), XDG_RUNTIME_DIR=str(runtime),
                   DBUS_SESSION_BUS_ADDRESS=f'unix:path={bus}')
        subprocess.run(['/usr/bin/systemctl', '--user', 'set-environment', *assignments],
                       env=env, capture_output=True, check=True, timeout=4)


def stage(uid, package, instance):
    if os.getuid() != 0 or uid < 1000:
        raise ValueError('Expected an unprivileged desktop account')
    account = pwd.getpwuid(uid)
    launcher_source = launcher_bytes(Path(__file__).read_bytes())
    files = {}
    mesa_version = None
    if package is not None and os.uname().machine == 'x86_64':
        manifest = json.loads((package / 'build-manifest.json').read_bytes())
        mesa_version = manifest.get('mesa_version')
        if (not isinstance(mesa_version, str) or not re.fullmatch(r'[0-9]+\.[0-9]+\.[0-9]+', mesa_version)
                or set(manifest.get('files', [])) != set(COMPONENTS)):
            raise ValueError('Invalid Venus ICD manifest')
        for name in COMPONENTS:
            with (package / name).open('rb') as stream:
                payload = stream.read((16 << 20) + 1)
            if not payload or len(payload) > 16 << 20 or digest(payload) != manifest['files'][name]:
                raise ValueError(f'Invalid Venus ICD component: {name}')
            files[name] = payload

    if arch_firefox_defaults_supported(bool(files)):
        try:
            configure_arch_firefox_default()
        except OSError as error:
            print(f'Cannot stage Firefox WebGPU default: {error}', file=sys.stderr)

    # The remainder writes into the account's home and may never run as root.
    os.initgroups(account.pw_name, account.pw_gid)
    os.setgid(account.pw_gid)
    os.setuid(account.pw_uid)
    home = Path(account.pw_dir)
    data = home / '.local/share'
    apps = data / 'applications'
    apps.mkdir(parents=True, exist_ok=True)
    remove_legacy_entries(apps)
    preserve_snap_entries(apps)
    if not files:
        return 'desktop-entries-only'
    configure_firefox(home)
    runtime = data / 'wsx/browser-interop'
    runtime.mkdir(mode=0o700, parents=True, exist_ok=True)
    identity = digest(launcher_source + b''.join(files.values()))
    version = runtime / identity
    version.mkdir(mode=0o700, exist_ok=True)
    for name, payload in files.items():
        replace(version / name, payload)
    script = version / 'launch.py'
    replace(script, launcher_source)
    replace(version / 'instance', instance.encode())
    if not loadable(version / 'libvulkan_virtio.so'):
        return 'incompatible-guest-abi'
    if mesa_version == '26.3.2':
        try:
            configure_stock_omarchy_chrome(version, home)
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            print(f'Cannot configure stock Omarchy Chrome: {error}', file=sys.stderr)
    refresh_browser_entries(script, home)
    watch_browser_entries(script, home)
    return 'ready'


def refresh_browser_entries(script, home):
    try:
        configure_snap_store_venus(script.parent, home)
    except (OSError, ValueError, KeyError):
        # A Snap runtime setup failure must not block other desktop entries.
        pass
    try:
        configure_chromium_snap(script.parent, home)
    except (OSError, ValueError):
        pass
    apps = home / '.local/share/applications'
    # Snap's privileged desktop launcher requires the original exported entry.
    snap_ids = preserve_snap_entries(apps)
    # The Desktop Entry Exec grammar does not use shell quoting.
    quoted = str(script).replace('\\', '\\\\').replace('"', '\\"').replace('`', '\\`').replace('$', '\\$').replace('%', '%%')
    launcher = f'/usr/bin/python3 -I "{quoted}"'
    chrome_launcher = launcher
    if OMARCHY_BROWSER.is_file():
        # Omarchy invokes only the first token for its hotkey and Web Apps.
        shim = script.parent / OMARCHY_CHROME_LAUNCHER
        if re.fullmatch(r'/[a-zA-Z0-9_./-]+', str(shim)):
            if not shim.is_file():
                replace(shim, launcher_bytes(script.read_bytes(), executable=True), 0o700)
            chrome_launcher = str(shim)
    native_firefox = cachyos_native_firefox()
    for ident, source in system_desktop_entries():
        if ident in snap_ids or source.parent == SNAP_APPS:
            continue
        try:
            destination = apps / ident
            if native_firefox and stock_firefox_entry(source):
                if (not destination.is_symlink() and destination.is_file()
                        and MARKER.encode() in destination.read_bytes().splitlines()):
                    destination.unlink()
                continue
            override_entry(source, destination,
                           lambda kind: chrome_launcher if kind == 'chrome' else launcher)
        except (OSError, UnicodeError):
            continue


def cachyos_native_firefox():
    # The Plasma Guest session already provides Zink and the system Venus ICD.
    # Keep the packaged Firefox entry when that stack is available.
    try:
        distro = Path('/etc/os-release').read_text().splitlines()
        if not any(line in ('NAME=CachyOS', 'NAME="CachyOS"') for line in distro):
            return False
        library = json.loads(SYSTEM_VENUS_ICD.read_text())['ICD']['library_path']
        return (os.access(NATIVE_FIREFOX, os.X_OK)
                and Path(library).name == 'libvulkan_virtio.so'
                and loadable(library))
    except (OSError, KeyError, TypeError, ValueError):
        return False


def stock_firefox_entry(source):
    group = ''
    for line in source.read_text().splitlines():
        if line.startswith('['):
            group = line
        if group == '[Desktop Entry]' and line.startswith('Exec='):
            command = desktop_exec(line[5:])
            return (command is not None and command[0] == 'firefox'
                    and Path(command[1][0]) == NATIVE_FIREFOX)
    return False


def watch_browser_entries(script, home):
    units = home / '.config/systemd/user'
    path_unit = f'{REFRESH_UNIT}.path'
    service_unit = f'{REFRESH_UNIT}.service'
    enabled = units / 'default.target.wants' / path_unit
    target = Path('..') / path_unit
    quoted = json.dumps(str(script).replace('%', '%%').replace('$', '$$'), ensure_ascii=False)
    watched = (*APPLICATION_DIRS, SNAP_STORE.parent)
    definitions = {
        path_unit: '[Path]\n' + ''.join(f'PathChanged={path}\n' for path in watched),
        service_unit: f'[Service]\nType=oneshot\nExecStart=/usr/bin/python3 -I {quoted} --refresh-desktop\n',
    }
    try:
        if (enabled.is_symlink() and enabled.readlink() != target
                or enabled.exists() and not enabled.is_symlink()):
            return
        for name in definitions:
            path = units / name
            if path.is_symlink() or (path.exists() and not path.read_text().startswith(UNIT_MARKER)):
                return
        enabled.parent.mkdir(parents=True, exist_ok=True)
        for name, definition in definitions.items():
            replace(units / name, (UNIT_MARKER + definition).encode())
        if not enabled.is_symlink():
            enabled.symlink_to(target)
        runtime = Path(f'/run/user/{os.getuid()}')
        bus = runtime / 'bus'
        if bus.is_socket():
            env = dict(os.environ, HOME=str(home), XDG_RUNTIME_DIR=str(runtime),
                       DBUS_SESSION_BUS_ADDRESS=f'unix:path={bus}')
            for args in (['daemon-reload'], ['start', path_unit]):
                subprocess.run(['/usr/bin/systemctl', '--user', *args],
                               env=env, capture_output=True, check=True, timeout=4)
    except (OSError, UnicodeError, subprocess.SubprocessError):
        # Initial discovery is still available if the user manager cannot watch.
        pass


def browser_options(flags):
    enabled = []
    preserved = []
    for flag in flags:
        option, _, value = flag.partition('=')
        if option in ('--use-webgpu-adapter', '--force-webgpu-compat'):
            continue
        if option == '--disable-features' and FEATURE in value.split(','):
            return None
        if option == '--enable-features':
            enabled.extend(x for x in value.split(',') if x)
        else:
            preserved.append(flag)
    return [*preserved, '--enable-features=' + ','.join(dict.fromkeys([*enabled, FEATURE]))]


def snap_driver(directory, kind, home):
    # Strict snaps can read their own common directory across revisions.
    target = home / 'snap' / kind / 'common/wsx-venus' / directory.name
    target.mkdir(mode=0o700, parents=True, exist_ok=True)
    for name in COMPONENTS:
        data = (directory / name).read_bytes()
        destination = target / name
        if not destination.is_file() or destination.read_bytes() != data:
            replace(destination, data)
    return target


def configure_chromium_snap(directory, home):
    if not CHROMIUM_SNAP.is_file():
        return
    init = home / '.chromium-browser.init'
    if init.is_symlink() or (init.exists() and not init.read_text().startswith(CHROMIUM_INIT_MARKER)):
        return
    instance = (directory / 'instance').read_text().strip()
    driver = snap_driver(directory, 'chromium', home) / 'virtio_icd.json'
    exports = ''.join(f'            export {key}={value}\n' for key, value in VENUS_INTEROP.items())
    exports += ''.join(f'            export {key}="${{{key}-{value}}}"\n'
                       for key, value in CHROMIUM_VENUS_DEFAULTS.items())
    # Both the menu and the store use the Snap's own launcher and init hook.
    payload = CHROMIUM_INIT_MARKER + f'''if [ "${{WSX_DESKTOP_INSTANCE:-}}" = {shlex.quote(instance)} ] &&
    [ -n "${{WAYLAND_DISPLAY:-}}" ] &&
    [ "${{SNAP_VERSION%%.*}}" -ge {CHROMIUM_INTEROP_MAJOR} ] 2>/dev/null &&
    [ -r {shlex.quote(str(driver))} ]; then
    case "$CHROMIUM_FLAGS" in
        *--enable-features=*|*--disable-features=*{FEATURE}*|*--use-webgpu-adapter=*|*--force-webgpu-compat*|*--ozone-platform=*) ;;
        *)
            CHROMIUM_FLAGS="$CHROMIUM_FLAGS --enable-features={FEATURE} --ozone-platform=wayland"
            export VK_DRIVER_FILES={shlex.quote(str(driver))}
{exports}            ;;
    esac
fi
'''
    if not init.exists() or init.read_bytes() != payload.encode():
        replace(init, payload.encode())


def configure_snap_store_venus(directory, home):
    try:
        revision = SNAP_STORE.resolve(strict=True).name
    except FileNotFoundError:
        return
    if not re.fullmatch(r'[0-9]+', revision):
        return
    # Use the Vulkan loader's XDG discovery inside the Snap so the stock
    # desktop command can keep using the session's Zink configuration.
    driver = snap_driver(directory, 'snap-store', home)
    manifest = json.loads((driver / 'virtio_icd.json').read_bytes())
    manifest['ICD']['library_path'] = str(driver / 'libvulkan_virtio.so')
    icds = home / 'snap/snap-store' / revision / '.config/vulkan/icd.d'
    icds.mkdir(parents=True, exist_ok=True)
    entry = icds / 'wsx-virtio_icd.json'
    payload = (json.dumps(manifest) + '\n').encode()
    if not entry.is_file() or entry.read_bytes() != payload:
        replace(entry, payload)


def firefox_snap_supports_venus():
    if not SNAP_MESA_2604.is_file():
        return False
    version = re.search(r'^version:\s*[\x27"]?(\d+)\.(\d+)\.(\d+)',
                        SNAP_MESA_2604.read_text(), re.MULTILINE)
    # Earlier Zink providers crash on mapping device-local Firefox buffers.
    if not version or tuple(map(int, version.groups())) < (26, 2, 4):
        return False
    result = subprocess.run(['/usr/bin/snap', 'connections', 'firefox'],
                            capture_output=True, text=True, timeout=5)
    return result.returncode == 0 and any(
        row.split()[:3] == ['content[gpu-2604]', 'firefox:gpu-2604', 'mesa-2604:gpu-2604']
        for row in result.stdout.splitlines()
    )


def gnome_owns_instance(instance):
    marker = f'WSX_DESKTOP_INSTANCE={instance}'.encode()
    for proc in Path('/proc').glob('[0-9]*'):
        try:
            if (proc.stat().st_uid == os.getuid()
                    and (proc / 'comm').read_text().strip() == 'gnome-shell'
                    and marker in (proc / 'environ').read_bytes().split(b'\0')):
                return True
        except OSError:
            continue
    return False


def active_wayland_session(directory):
    pinned_instance = (directory / 'instance').read_text().strip()
    session = subprocess.run(['/usr/bin/systemctl', '--user', 'show-environment'],
                             capture_output=True, text=True, timeout=5)
    session_vars = session.stdout.splitlines()
    return (session.returncode == 0
            and any(line.startswith('WAYLAND_DISPLAY=') for line in session_vars)
            and (f'WSX_DESKTOP_INSTANCE={pinned_instance}' in session_vars
                 or gnome_owns_instance(pinned_instance)))


def adapted_launch(kind, browser, base, arguments=()):
    directory = Path(__file__).resolve().parent
    if (not active_wayland_session(directory)
            or not (directory / 'virtio_icd.json').is_file()
            or not loadable(directory / 'libvulkan_virtio.so')):
        return None
    with browser.open('rb') as stream:
        wrapper = stream.read(16 * 1024)
    sandbox_package = (browser.resolve().is_relative_to('/snap') or
                       b'/snap/bin/' in wrapper or b'snap run ' in wrapper or
                       '/flatpak/' in str(browser.resolve()) or b'flatpak run ' in wrapper)
    if kind == 'firefox':
        firefox_snap = browser in (FIREFOX_SNAP, SEEDED_FIREFOX)
        if ((sandbox_package and not firefox_snap)
                or base.get('MOZ_ENABLE_WAYLAND') == '0'
                or base.get('GDK_BACKEND', '').split(',')[0] == 'x11'
                or base.get('LIBGL_ALWAYS_SOFTWARE', '').lower() in ('1', 'true', 'yes', 'on')
                or any(arg in ('-headless', '--headless') for arg in arguments)):
            return None
        if firefox_snap and not firefox_snap_supports_venus():
            return None
        driver = snap_driver(directory, kind, Path.home()) if firefox_snap else directory
        env = dict(base, VK_DRIVER_FILES=str(driver / 'virtio_icd.json'))
        env.setdefault('MESA_LOADER_DRIVER_OVERRIDE', 'zink')
        env.setdefault('GALLIUM_DRIVER', 'zink')
        return browser, [], env

    config = Path(base.get('XDG_CONFIG_HOME') or Path.home() / '.config') / f'{kind}-flags.conf'
    executable = browser
    # Omarchy's wrapper supplies these flags itself. Apply the two per-launch
    # substitutions at the next wrapper so the originals are not reapplied.
    omarchy_wrapper = (kind == 'chrome' and b'/opt/google/chrome/google-chrome $CHROME_USER_FLAGS' in wrapper
                       and CHROME_WRAPPER.is_file())
    flags = [word for line in config.read_text().splitlines() if not line.startswith('#')
             for word in line.split()] if config.is_file() else []
    if omarchy_wrapper:
        executable = CHROME_WRAPPER
        if not config.is_file():
            flags = base.get('CHROME_USER_FLAGS', '').split()
    if '--' in arguments:
        return None
    desktop_flags = [flag for flag in arguments if flag.startswith('--')]
    explicit = [*flags, *desktop_flags]
    if any(flag.split('=', 1)[0] in ('--use-webgpu-adapter', '--force-webgpu-compat') for flag in explicit):
        return None
    # Preserve desktop action arguments and merge feature settings at the end.
    adapted = browser_options([*flags, *(flag for flag in desktop_flags
                                         if flag.startswith(('--enable-features=', '--disable-features=')))])
    ozone = next((flag for flag in reversed(explicit) if flag.startswith('--ozone-platform=')), None)
    if ozone and ozone != '--ozone-platform=wayland':
        return None
    chromium_snap = kind == 'chromium' and browser == CHROMIUM_SNAP
    if sandbox_package and not chromium_snap:
        return None
    proc = subprocess.run([browser, '--version'], capture_output=True, text=True, timeout=5)
    version = re.match(r'(?:Google Chrome|Chromium) (\d+)\.\d+', proc.stdout.strip())
    if adapted and version and int(version[1]) >= CHROMIUM_INTEROP_MAJOR:
        driver = snap_driver(directory, kind, Path.home()) if chromium_snap else directory
        env = {**base, **VENUS_INTEROP, 'VK_DRIVER_FILES': str(driver / 'virtio_icd.json')}
        for key, value in CHROMIUM_VENUS_DEFAULTS.items():
            env.setdefault(key, value)
        # The installed wrapper already supplies its own non-feature flags.
        flags_to_pass = adapted if omarchy_wrapper else adapted[-1:]
        if ozone is None:
            flags_to_pass.append('--ozone-platform=wayland')
        return executable, flags_to_pass, env
    return None


def launch(kind, urls, omarchy=False):
    if os.geteuid() == 0:
        raise ValueError('The browser must run as the desktop user')
    if any(url.startswith('-') and not (omarchy and (
            url in ('--new-window', '--incognito') or url.startswith('--app='))) for url in urls):
        raise ValueError('Expected browser URLs')
    browser = find_browser(kind)
    if browser is None:
        raise SystemExit(f'An installed {kind} browser is required')
    launch_desktop([str(browser), *urls])


def launch_desktop(argv):
    if os.geteuid() == 0:
        raise ValueError('The browser must run as the desktop user')
    original = os.environ.copy()
    command = desktop_command(argv)
    if command:
        kind, browser_argv, additions = command
        base = dict(original, **additions)
        path = shutil.which(browser_argv[0], path=base.get('PATH'))
        if path:
            try:
                candidate = adapted_launch(kind, Path(path), base, browser_argv[1:])
                if candidate:
                    executable, flags, env = candidate
                    os.execve(executable, [str(executable), *browser_argv[1:], *flags], env)
            except (OSError, ValueError, subprocess.SubprocessError):
                pass
    os.execvpe(argv[0], argv, original)


if __name__ == '__main__':
    if sys.argv[1:2] == ['--desktop'] and len(sys.argv) > 2:
        launch_desktop(sys.argv[2:])
    elif Path(sys.argv[0]).name == OMARCHY_CHROME_LAUNCHER:
        launch('chrome', sys.argv[1:] or ['--new-window'], omarchy=True)
    elif sys.argv[1:] == ['--refresh-desktop']:
        script = Path(__file__).resolve()
        if os.geteuid() != 0 and active_wayland_session(script.parent):
            refresh_browser_entries(script, Path.home())
    elif sys.argv[1:2] == ['--install'] and len(sys.argv) == 5:
        print(stage(int(sys.argv[2]), None if sys.argv[3] == '-' else Path(sys.argv[3]), sys.argv[4]))
    elif sys.argv[1:2] == ['--launch'] and len(sys.argv) >= 3 and sys.argv[2] in BROWSERS:
        launch(sys.argv[2], sys.argv[3:])
    else:
        raise SystemExit('Expected --install or --launch')
