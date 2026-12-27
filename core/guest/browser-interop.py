#!/usr/bin/env python3
"""Use session graphics for native browsers and preserve confined package launchers."""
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
SESSION_ROOT = Path('/run')
GUEST_PROFILE = Path('/usr/lib/wsx/guest-profile.json')
DEBIAN_FIREFOX = Path('/usr/lib/firefox-esr/firefox-esr')
NATIVE_FIREFOX = Path('/usr/lib/firefox/firefox')
SYSTEM_VENUS_ICD = Path('/usr/share/vulkan/icd.d/virtio_icd.json')
ICD_SELECTORS = ('VK_DRIVER_FILES', 'VK_ICD_FILENAMES')
SEEDED_FIREFOX = Path('/usr/lib/wsx/launch-seeded-firefox')
SNAP_STORE = Path('/snap/snap-store/current')
OMARCHY_BROWSER = Path('/usr/bin/omarchy-cmd-default-browser')
OMARCHY_CHROME_LAUNCHER = 'wsx-omarchy-chrome'
OMARCHY_PREWARM = Path('/usr/bin/omarchy-launch-browser-prewarm')
OMARCHY_NATIVE = {
    'google-chrome.desktop': ('chrome', '/usr/bin/google-chrome-stable'),
    'chromium.desktop': ('chromium', '/usr/bin/chromium'),
}
PREWARM_OVERRIDE = '.config/systemd/user/omarchy-browser-prewarm.service.d/96-wsx-browser.conf'
FEATURE = 'ForceEnableWebGpuInterop'
CHROMIUM_INTEROP_MAJOR = 158
ZINK_FLAGS = ('--use-webgpu-adapter=opengles', '--force-webgpu-compat')
MANAGED_ZINK = ['# WSX WebGPU compatibility', *ZINK_FLAGS]
VENUS_INTEROP = {
    'WSX_VENUS_OPAQUE_SEMAPHORE': '1',
    'WSX_VENUS_PROBE_OPTIMAL_OPAQUE_IMAGE': '1',
    'WSX_VENUS_PROBE_CANVAS_ALIAS': '1',
    'WSX_VENUS_PROBE_ZINK_CANVAS': '1',
}
# Keep explicit opt-outs from previously generated Omarchy settings.
VENUS_DRIVER_DEFAULTS = {
    'WSX_VENUS_MERGE_SUBMIT_ACK',
    'WSX_VENUS_SMALL_UPLOAD_REUSE',
    'WSX_VENUS_DMA_BUF_REUSE',
    'WSX_VENUS_DEPENDENCY_ADMISSION',
}
OMARCHY_VENUS_DEFAULTS = {
    **VENUS_INTEROP,
    'WSX_VENUS_ASYNC_SYNC_FILE_EXPORT': '1',
}
CHROMIUM_INIT_MARKER = '# Managed by WSX Chromium Snap interop\n'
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


def arch_firefox_defaults_supported(paired):
    # Older Plasma images may not advertise their graphics stack.
    if cachyos_native_firefox():
        return True
    if not paired:
        return False
    try:
        profile = json.loads(GUEST_PROFILE.read_bytes())
    except (OSError, ValueError):
        return False
    return (isinstance(profile, dict) and profile.get('schema_version') == 1
            and profile.get('graphics_stack') == 'arch-system'
            and profile.get('implementation') in ('plasma', 'hyprland'))


def debian_gnome():
    try:
        profile = json.loads(GUEST_PROFILE.read_bytes())
    except (OSError, ValueError):
        return False
    return (isinstance(profile, dict) and profile.get('schema_version') == 1
            and profile.get('implementation') == 'mutter'
            and profile.get('graphics_stack') == 'debian-system')


def configure_firefox_default(directory):
    # Stage before package installation too: the menu watcher runs unprivileged.
    # A Firefox default leaves explicit user preferences and policies in control.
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


def run_user_systemctl(home, *commands):
    runtime = Path(f'/run/user/{os.getuid()}')
    bus = runtime / 'bus'
    if bus.is_socket():
        env = dict(os.environ, HOME=str(home), XDG_RUNTIME_DIR=str(runtime),
                   DBUS_SESSION_BUS_ADDRESS=f'unix:path={bus}')
        output = b''
        for args in commands:
            result = subprocess.run(['/usr/bin/systemctl', '--user', *args],
                                    env=env, capture_output=True, check=True, timeout=4)
            output = result.stdout
        return output.decode(errors='replace')


def system_venus():
    # Match the native desktop's candidate order. Never search browser
    # directories or substitute a 32-bit manifest for a missing native one.
    for path in (SYSTEM_VENUS_ICD, SYSTEM_VENUS_ICD.with_name('virtio_icd.x86_64.json')):
        try:
            if path.is_symlink() or not path.is_file():
                continue
            with path.open('rb') as stream:
                raw = stream.read(2 * 1024 * 1024 + 1)
            if len(raw) > 2 * 1024 * 1024:
                continue
            icd = json.loads(raw)['ICD']
            library = icd['library_path']
            if (library in ('libvulkan_virtio.so', '/usr/lib/libvulkan_virtio.so',
                            '/usr/lib/x86_64-linux-gnu/libvulkan_virtio.so')
                    and icd.get('library_arch') in (None, '64')):
                return path, library
        except (OSError, KeyError, TypeError, ValueError, RecursionError):
            continue
    return None


def legacy_browser_icd(value, home):
    path = Path(value)
    return (path.name == 'virtio_icd.json'
            and path.parent.parent == home / '.local/share/wsx/browser-interop'
            and re.fullmatch('[0-9a-f]{64}', path.parent.name) is not None)


def retire_omarchy_overrides(home):
    # Older releases exported the browser ICD to every user service. Only
    # migrate our content-addressed path and the explicitly marked drop-in.
    settings = home / '.config/environment.d/95-wsx-venus.conf'
    prewarm = home / '.config/systemd/user/omarchy-browser-prewarm.service.d/95-wsx-venus.conf'
    changed = False
    if not prewarm.is_symlink() and prewarm.is_file() and prewarm.read_text().startswith(UNIT_MARKER):
        prewarm.unlink()
        changed = True
    if not settings.is_symlink() and settings.is_file():
        rows = settings.read_text().splitlines()
        if any(row.startswith('VK_DRIVER_FILES=') and legacy_browser_icd(row.split('=', 1)[1], home)
               for row in rows):
            keep = []
            for row in rows:
                key, _, value = row.partition('=')
                if key == 'VK_DRIVER_FILES' and legacy_browser_icd(value, home):
                    continue
                if value == '1' and (key in OMARCHY_VENUS_DEFAULTS or key in VENUS_DRIVER_DEFAULTS):
                    continue
                keep.append(row)
            if keep:
                replace(settings, ('\n'.join(keep) + '\n').encode())
            else:
                settings.unlink()
            changed = True
    if changed:
        manager = run_user_systemctl(home, ['daemon-reload'], ['show-environment'])
        for row in (manager or '').splitlines():
            if row.startswith('VK_DRIVER_FILES=') and legacy_browser_icd(row.split('=', 1)[1], home):
                stock = system_venus()
                if stock and not any(line.startswith('VK_ICD_FILENAMES=') for line in manager.splitlines()):
                    run_user_systemctl(home, ['set-environment', f'VK_DRIVER_FILES={stock[0]}'])
                else:
                    run_user_systemctl(home, ['unset-environment', 'VK_DRIVER_FILES'])


def without_managed_zink(rows):
    for index, row in enumerate(rows):
        if row == MANAGED_ZINK[0] and rows[index:index + len(MANAGED_ZINK)] == MANAGED_ZINK:
            return rows[:index] + rows[index + len(MANAGED_ZINK):]
    return rows.copy()


def configure_prewarm(home, script):
    # Omarchy only prewarms known native executables. Route our own entries
    # through the same per-process policy as menu launches and hotkeys.
    path = home / PREWARM_OVERRIDE
    if path.is_symlink() or (path.exists() and not path.read_text().startswith(UNIT_MARKER)):
        return
    if script is None:
        if path.exists():
            path.unlink()
            run_user_systemctl(home, ['daemon-reload'])
        return
    if not OMARCHY_PREWARM.is_file():
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    data = (UNIT_MARKER + '[Service]\nExecStart=\n'
            + f'ExecStart=/usr/bin/python3 -I {script} --prewarm\n').encode()
    if not path.exists() or path.read_bytes() != data:
        replace(path, data)
        run_user_systemctl(home, ['daemon-reload'])


def prewarm():
    if os.geteuid() == 0:
        raise ValueError('The browser must run as the desktop user')
    default = subprocess.run([OMARCHY_BROWSER], capture_output=True, text=True, timeout=5)
    ident = default.stdout.strip()
    if default.returncode == 0 and ident in OMARCHY_NATIVE:
        kind, browser = OMARCHY_NATIVE[ident]
        entry = Path.home() / '.local/share/applications' / ident
        shim = Path(__file__).resolve().parent / f'wsx-omarchy-{kind}'
        if entry.is_file() and not entry.is_symlink():
            lines = entry.read_text().splitlines()
            if MARKER in lines and any(line.startswith(f'Exec={shim} --desktop {browser} ')
                                       for line in lines):
                launch_desktop([browser, '--no-startup-window', '--keep-alive-for-test'])
                return
    os.execv(OMARCHY_PREWARM, [str(OMARCHY_PREWARM)])


def retire_compat_flags(home):
    for kind in ('chrome', 'chromium'):
        flags = home / '.config' / f'{kind}-flags.conf'
        if not flags.is_symlink() and flags.is_file():
            original = flags.read_text().splitlines()
            rows = without_managed_zink(original)
            if rows != original:
                replace(flags, ('\n'.join(rows) + '\n').encode())


def stage(uid, instance, paired):
    if os.getuid() != 0 or uid < 1000:
        raise ValueError('Expected an unprivileged desktop account')
    account = pwd.getpwuid(uid)
    launcher_source = launcher_bytes(Path(__file__).read_bytes())
    try:
        if paired and debian_gnome():
            if os.access(DEBIAN_FIREFOX, os.X_OK) and system_venus():
                configure_firefox_default(DEBIAN_FIREFOX.parent)
        elif arch_firefox_defaults_supported(paired):
            configure_firefox_default(NATIVE_FIREFOX.parent)
    except OSError as error:
        print(f'Cannot stage Firefox WebGPU default: {error}', file=sys.stderr)

    # The remainder writes into the account's home and may never run as root.
    os.initgroups(account.pw_name, account.pw_gid)
    os.setgid(account.pw_gid)
    os.setuid(account.pw_uid)
    home = Path(account.pw_dir)
    os.environ['HOME'] = str(home)
    data = home / '.local/share'
    apps = data / 'applications'
    apps.mkdir(parents=True, exist_ok=True)
    remove_legacy_entries(apps)
    preserve_snap_entries(apps)
    try:
        retire_snap_overrides(home)
        retire_omarchy_overrides(home)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f'Cannot retire legacy browser settings: {error}', file=sys.stderr)
    retire_compat_flags(home)
    if not paired:
        configure_prewarm(home, None)
        return 'desktop-entries-only'
    configure_firefox(home)
    runtime = data / 'wsx/browser-interop'
    runtime.mkdir(mode=0o700, parents=True, exist_ok=True)
    identity = digest(launcher_source)
    version = runtime / identity
    version.mkdir(mode=0o700, exist_ok=True)
    script = version / 'launch.py'
    replace(script, launcher_source)
    replace(version / 'instance', instance.encode())
    refresh_browser_entries(script, home)
    watch_browser_entries(script, home)
    return 'ready'


def refresh_browser_entries(script, home):
    apps = home / '.local/share/applications'
    # Snap's privileged desktop launcher requires the original exported entry.
    snap_ids = preserve_snap_entries(apps)
    # The Desktop Entry Exec grammar does not use shell quoting.
    quoted = str(script).replace('\\', '\\\\').replace('"', '\\"').replace('`', '\\`').replace('$', '\\$').replace('%', '%%')
    launcher = f'/usr/bin/python3 -I "{quoted}"'
    shims = {}
    if OMARCHY_BROWSER.is_file() and re.fullmatch(r'/[a-zA-Z0-9_./-]+', str(script)):
        # Omarchy invokes only the first token for hotkeys and Web Apps.
        for kind, _ in OMARCHY_NATIVE.values():
            shim = script.parent / f'wsx-omarchy-{kind}'
            if not shim.is_file():
                replace(shim, launcher_bytes(script.read_bytes(), executable=True), 0o700)
            shims[kind] = str(shim)
        configure_prewarm(home, script)
    for ident, source in system_desktop_entries():
        if ident in snap_ids or source.parent == SNAP_APPS:
            continue
        try:
            destination = apps / ident
            # Migrate the previous link to the package's original desktop file.
            if (shims and ident in OMARCHY_NATIVE and destination.is_symlink()
                    and destination.resolve() == source and source.parent == Path('/usr/share/applications')):
                destination.unlink()
            override_entry(source, destination, lambda kind: shims.get(kind, launcher))
        except (OSError, UnicodeError):
            continue


def cachyos_native_firefox():
    # The stock Venus ICD also supports the WebGPU preference fallback.
    try:
        distro = Path('/etc/os-release').read_text().splitlines()
        if not any(line in ('NAME=CachyOS', 'NAME="CachyOS"') for line in distro):
            return False
        stock = system_venus()
        return bool(stock and os.access(NATIVE_FIREFOX, os.X_OK) and loadable(stock[1]))
    except (OSError, KeyError, TypeError, ValueError):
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
        run_user_systemctl(home, ['daemon-reload'], ['start', path_unit])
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


def retire_snap_overrides(home):
    init = home / '.chromium-browser.init'
    if not init.is_symlink() and init.is_file() and init.read_text().startswith(CHROMIUM_INIT_MARKER):
        init.unlink()
    # Only remove manifests referring to the old per-user WSX bundle.
    store = home / 'snap/snap-store'
    for entry in store.glob('*/.config/vulkan/icd.d/wsx-virtio_icd.json'):
        revision = entry.relative_to(store).parts[0]
        if not revision.isdigit() or entry.is_symlink() or not entry.is_file():
            continue
        try:
            library = Path(json.loads(entry.read_bytes())['ICD']['library_path'])
        except (OSError, ValueError, KeyError, TypeError):
            continue
        if (library.name == 'libvulkan_virtio.so'
                and library.parent.parent == store / 'common/wsx-venus'
                and re.fullmatch('[0-9a-f]{64}', library.parent.name)):
            entry.unlink()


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
    if session.returncode != 0:
        return False
    pinned = f'WSX_DESKTOP_INSTANCE={pinned_instance}' in session_vars
    if any(line.startswith('WAYLAND_DISPLAY=') for line in session_vars):
        return pinned or gnome_owns_instance(pinned_instance)
    # Debian GNOME passes its Wayland socket directly to menu applications.
    display = os.environ.get('WAYLAND_DISPLAY', '')
    return bool(pinned and debian_gnome()
                and os.environ.get('WSX_DESKTOP_INSTANCE') == pinned_instance
                and re.fullmatch(r'wayland-[0-9]+', display)
                and (Path('/run/user') / str(os.getuid()) / display).is_socket())


def browser_major(browser):
    proc = subprocess.run([browser, '--version'], capture_output=True, text=True, timeout=5)
    match = re.match(r'(?:Google Chrome|Chromium) (\d+)\.\d+', proc.stdout.strip())
    return int(match[1]) if match and proc.returncode == 0 else 0


def chromium_compat(major, driver, explicit):
    drivers = (str(SYSTEM_VENUS_ICD), str(SYSTEM_VENUS_ICD.with_name('virtio_icd.x86_64.json')),
               '/usr/lib/wsx/runtime/venus/virtio_icd.json')
    if major < 159 or driver not in drivers:
        return False
    return not any(flag.split('=', 1)[0] in (
        '--disable-gpu', '--disable-webgpu', '--use-angle', '--use-gl', '--use-vulkan',
        '--disable-vulkan', '--disable-vulkan-surface', '--headless',
        '--use-webgpu-adapter', '--force-webgpu-compat',
    ) or (flag.startswith(('--disable-features=', '--enable-features=')) and any(
        re.split('[<:]', f)[0] in ('Vulkan', 'DefaultANGLEVulkan', 'VulkanFromANGLE', 'WebGPUService')
        for f in flag.partition('=')[2].split(','))) for flag in explicit)


def session_chromium_compat(major, env, explicit):
    # Respect explicit driver, feature and layer choices across desktops.
    if any(env.get(key) for key in ('VK_INSTANCE_LAYERS', 'VK_LAYER_PATH', 'VK_ADD_LAYER_PATH',
                                    'VK_LOADER_LAYERS_DISABLE', 'VK_LOADER_LAYERS_ENABLE')):
        return False
    return (env.get('GALLIUM_DRIVER', 'zink') == 'zink'
            and env.get('MESA_LOADER_DRIVER_OVERRIDE', 'zink') == 'zink'
            and env.get('LIBGL_ALWAYS_SOFTWARE', '').lower() not in ('1', 'true', 'yes', 'on')
            and not env.get('VK_ICD_FILENAMES')
            and chromium_compat(major, env.get('VK_DRIVER_FILES'), explicit))


def adapted_launch(kind, browser, base, arguments=()):
    directory = Path(__file__).resolve().parent
    if not active_wayland_session(directory):
        return None
    if browser in (FIREFOX_SNAP, SEEDED_FIREFOX, CHROMIUM_SNAP):
        return None
    # Preserve explicit loader choices and the distribution's session variants.
    env = base.copy()
    for key in ICD_SELECTORS:
        if env.get(key) and legacy_browser_icd(env[key], Path.home()):
            del env[key]
    if not any(key in env for key in ICD_SELECTORS):
        stock = system_venus()
        if stock:
            env['VK_DRIVER_FILES'] = str(stock[0])
    with browser.open('rb') as stream:
        wrapper = stream.read(16 * 1024)
    sandbox_package = (browser.resolve().is_relative_to('/snap') or
                       b'/snap/bin/' in wrapper or b'snap run ' in wrapper or
                       '/flatpak/' in str(browser.resolve()) or b'flatpak run ' in wrapper)
    if kind == 'firefox':
        if (sandbox_package
                or base.get('MOZ_ENABLE_WAYLAND') == '0'
                or base.get('GDK_BACKEND', '').split(',')[0] == 'x11'
                or base.get('LIBGL_ALWAYS_SOFTWARE', '').lower() in ('1', 'true', 'yes', 'on')
                or any(arg in ('-headless', '--headless') for arg in arguments)):
            return None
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
    if sandbox_package:
        return None
    major = browser_major(browser)
    if adapted and major >= CHROMIUM_INTEROP_MAJOR:
        # The installed wrapper already supplies its own non-feature flags.
        flags_to_pass = adapted if omarchy_wrapper else adapted[-1:]
        if session_chromium_compat(major, env, explicit):
            instance = (directory / 'instance').read_text().strip()
            layer = SESSION_ROOT / f'wsx-browser-{instance}'
            if (major == 159 and re.fullmatch('[a-f0-9-]{36}', instance)
                    and (layer / 'browser.json').is_file() and (layer / 'browser.so').is_file()):
                env['VK_ADD_LAYER_PATH'] = str(layer)
                env['VK_INSTANCE_LAYERS'] = 'VK_LAYER_WSX_browser'
                features = [f for f in adapted[-1].partition('=')[2].split(',') if f != FEATURE]
                features.extend(['Vulkan', 'VulkanFromANGLE', 'DefaultANGLEVulkan'])
                flags_to_pass[-1] = '--enable-features=' + ','.join(dict.fromkeys(features))
            else:
                env.setdefault('GALLIUM_DRIVER', 'zink')
                env.setdefault('MESA_LOADER_DRIVER_OVERRIDE', 'zink')
                flags_to_pass.extend(ZINK_FLAGS)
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
    elif sys.argv[1:] == ['--prewarm']:
        prewarm()
    elif Path(sys.argv[0]).name in (OMARCHY_CHROME_LAUNCHER, 'wsx-omarchy-chromium'):
        kind = Path(sys.argv[0]).name.split('-')[-1]
        launch(kind, sys.argv[1:] or ['--new-window'], omarchy=True)
    elif sys.argv[1:] == ['--refresh-desktop']:
        script = Path(__file__).resolve()
        if os.geteuid() != 0 and active_wayland_session(script.parent):
            refresh_browser_entries(script, Path.home())
    elif sys.argv[1:2] == ['--install'] and len(sys.argv) == 5:
        if sys.argv[3] not in ('-', 'system'):
            raise ValueError('Unexpected browser graphics mode')
        print(stage(int(sys.argv[2]), sys.argv[4], paired=sys.argv[3] == 'system'))
    elif sys.argv[1:2] == ['--launch'] and len(sys.argv) >= 3 and sys.argv[2] in BROWSERS:
        launch(sys.argv[2], sys.argv[3:])
    else:
        raise SystemExit('Expected --install or --launch')
