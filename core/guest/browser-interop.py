#!/usr/bin/env python3
"""Stage a WSX Venus ICD and launch native Chromium-family browsers."""
import configparser
import hashlib
import json
import os
from pathlib import Path
import pwd
import re
import subprocess
import sys
from tempfile import NamedTemporaryFile

CHROME_WRAPPER = Path('/opt/google/chrome/google-chrome')
CHROMIUM_SNAP = Path('/snap/bin/chromium')
OMARCHY_BROWSER = Path('/usr/bin/omarchy-cmd-default-browser')
OMARCHY_CHROME_LAUNCHER = 'wsx-omarchy-chrome'
FEATURE = 'ForceEnableWebGpuInterop'
COMPONENTS = ('libvulkan_virtio.so', 'virtio_icd.json')
MARKER = 'X-WSX-Browser-Interop=true'
SNAP_APPS = Path('/var/lib/snapd/desktop/applications')
BROWSERS = {
    'chrome': ('google-chrome-stable', 'google-chrome'),
    'chromium': ('chromium', 'chromium-browser'),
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


def digest(data):
    return hashlib.sha256(data).hexdigest()


def write_entry(path, content):
    if path.is_symlink():
        return
    if path.exists() and MARKER not in path.read_text().splitlines():
        return
    payload = content.replace('[Desktop Entry]\n', f'[Desktop Entry]\n{MARKER}\n', 1).encode()
    if not path.exists() or path.read_bytes() != payload:
        replace(path, payload)


def override_entry(source, destination, command=None, chrome_launcher=None):
    if not source.is_file():
        return
    content = source.read_text()
    if command:
        header, separator, actions = content.partition('\n[Desktop Action ')
        header = re.sub(r'^Exec=.*$', lambda _: f'Exec={command}', header, count=1, flags=re.M)
        header = re.sub(r'^DBusActivatable=true$', 'DBusActivatable=false', header, flags=re.M)
        if chrome_launcher:
            actions = re.sub(r'^Exec=(?:/usr/bin/)?google-chrome(?:-stable)?(?=\s|$)',
                             lambda _: f'Exec={chrome_launcher}', actions, flags=re.M)
        content = header + separator + actions
    write_entry(destination, content)


def remove_legacy_entries(apps):
    for kind in BROWSERS:
        path = apps / f'wsx-{kind}-vulkan.desktop'
        if not path.is_symlink() and path.is_file() and MARKER in path.read_text().splitlines():
            path.unlink(missing_ok=True)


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
        preferences = directory / 'user.js'
        if preferences.is_symlink():
            continue
        existing = preferences.read_bytes() if preferences.exists() else b''
        if not re.search(rb'user_pref\s*\(\s*["\x27]dom\.webgpu\.enabled["\x27]', existing):
            replace(preferences, existing.rstrip(b'\n') + (b'\n' if existing else b'')
                    + b'user_pref("dom.webgpu.enabled", true);\n')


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


def stage(uid, package, instance):
    if os.getuid() != 0 or uid < 1000:
        raise ValueError('Expected an unprivileged desktop account')
    account = pwd.getpwuid(uid)
    launcher = Path(__file__).read_bytes()
    files = {}
    if package is not None and os.uname().machine == 'x86_64':
        manifest = json.loads((package / 'build-manifest.json').read_bytes())
        if manifest.get('mesa_version') != '26.3.1' or set(manifest.get('files', [])) != set(COMPONENTS):
            raise ValueError('Invalid Venus ICD manifest')
        for name in COMPONENTS:
            with (package / name).open('rb') as stream:
                payload = stream.read((16 << 20) + 1)
            if not payload or len(payload) > 16 << 20 or digest(payload) != manifest['files'][name]:
                raise ValueError(f'Invalid Venus ICD component: {name}')
            files[name] = payload

    # The remainder writes into the account's home and may never run as root.
    os.initgroups(account.pw_name, account.pw_gid)
    os.setgid(account.pw_gid)
    os.setuid(account.pw_uid)
    home = Path(account.pw_dir)
    data = home / '.local/share'
    apps = data / 'applications'
    apps.mkdir(parents=True, exist_ok=True)
    remove_legacy_entries(apps)
    store = 'snap-store_snap-store.desktop'
    override_entry(SNAP_APPS / store, apps / store)
    if not files:
        return 'desktop-entries-only'
    configure_firefox(home)
    runtime = data / 'wsx/browser-interop'
    runtime.mkdir(mode=0o700, parents=True, exist_ok=True)
    identity = digest(launcher + b''.join(files.values()))
    version = runtime / identity
    version.mkdir(mode=0o700, exist_ok=True)
    for name, payload in files.items():
        replace(version / name, payload)
    script = version / 'launch.py'
    replace(script, launcher)
    replace(version / 'instance', instance.encode())
    if not loadable(version / 'libvulkan_virtio.so'):
        return 'incompatible-guest-abi'
    # The Desktop Entry Exec grammar does not use shell quoting.
    quoted = str(script).replace('\\', '\\\\').replace('"', '\\"').replace('`', '\\`').replace('$', '\\$').replace('%', '%%')
    for kind, names in BROWSERS.items():
        browser = find_browser(kind)
        if browser is None:
            continue
        command = f'/usr/bin/python3 -I "{quoted}" --launch {kind} %U'
        chrome_launcher = None
        if kind == 'chrome' and OMARCHY_BROWSER.is_file():
            # Omarchy's hotkey and web-app launcher read only the first Exec
            # token. Its stock prewarm service skips wrappers, so it cannot
            # claim Chrome's profile before this launcher applies the ICD.
            shim = version / OMARCHY_CHROME_LAUNCHER
            if re.fullmatch(r'/[a-zA-Z0-9_./-]+', str(shim)):
                replace(shim, launcher.replace(b'#!/usr/bin/env python3\n',
                                              b'#!/usr/bin/python3 -I\n', 1), 0o700)
                chrome_launcher = str(shim)
                command = f'{chrome_launcher} %U'
        sources = ((SNAP_APPS / 'chromium_chromium.desktop',) if browser == CHROMIUM_SNAP else
                   (Path('/usr/share/applications') / f'{name}.desktop' for name in names))
        for source in sources:
            override_entry(source, apps / source.name, command, chrome_launcher)
    return 'ready'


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


def snap_driver(directory):
    # Strict snaps can read their own common directory across revisions.
    target = Path.home() / 'snap/chromium/common/wsx-venus' / directory.name
    target.mkdir(mode=0o700, parents=True, exist_ok=True)
    for name in COMPONENTS:
        data = (directory / name).read_bytes()
        destination = target / name
        if not destination.is_file() or destination.read_bytes() != data:
            replace(destination, data)
    return target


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


def adapted_launch(kind, browser, base):
    directory = Path(__file__).resolve().parent
    base = os.environ.copy()
    pinned_instance = (directory / 'instance').read_text().strip()
    session = subprocess.run(['/usr/bin/systemctl', '--user', 'show-environment'],
                             capture_output=True, text=True, timeout=5)
    session_vars = session.stdout.splitlines()
    admitted = (session.returncode == 0
                and any(line.startswith('WAYLAND_DISPLAY=') for line in session_vars)
                and (f'WSX_DESKTOP_INSTANCE={pinned_instance}' in session_vars
                     or gnome_owns_instance(pinned_instance)))
    config = Path(base.get('XDG_CONFIG_HOME') or Path.home() / '.config') / f'{kind}-flags.conf'
    with browser.open('rb') as stream:
        wrapper = stream.read(16 * 1024)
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
    # Native Chromium launchers may load flags themselves. A user-selected
    # WebGPU backend receives the original launch behavior in that case.
    elif any(flag.split('=', 1)[0] in ('--use-webgpu-adapter', '--force-webgpu-compat') for flag in flags):
        return None
    adapted = browser_options(flags)
    ozone = next((flag for flag in reversed(flags) if flag.startswith('--ozone-platform=')), None)
    if ozone and ozone != '--ozone-platform=wayland':
        return None
    chromium_snap = kind == 'chromium' and browser == CHROMIUM_SNAP
    sandbox_package = (browser.resolve().is_relative_to('/snap') or
                       b'/snap/bin/' in wrapper or b'snap run ' in wrapper or
                       browser.name == 'chromium-browser')
    if sandbox_package and not chromium_snap:
        return None
    proc = subprocess.run([browser, '--version'], capture_output=True, text=True, timeout=5)
    version = re.match(r'(?:Google Chrome|Chromium) (\d+)\.\d+', proc.stdout.strip())
    if (adapted and admitted and version and int(version[1]) >= 158
            and (directory / 'virtio_icd.json').is_file()
            and loadable(directory / 'libvulkan_virtio.so')):
        driver = snap_driver(directory) if chromium_snap else directory
        env = dict(base, VK_DRIVER_FILES=str(driver / 'virtio_icd.json'),
                   WSX_VENUS_OPAQUE_SEMAPHORE='1', WSX_VENUS_PROBE_OPTIMAL_OPAQUE_IMAGE='1',
                   WSX_VENUS_PROBE_CANVAS_ALIAS='1', WSX_VENUS_PROBE_ZINK_CANVAS='1')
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
        raise SystemExit('A native Chrome or Chromium installation is required')
    base = os.environ.copy()
    try:
        candidate = adapted_launch(kind, browser, base)
        if candidate:
            executable, flags, env = candidate
            os.execve(executable, [str(executable), *flags, *urls], env)
    except (OSError, ValueError, subprocess.SubprocessError):
        pass
    os.execve(browser, [str(browser), *urls], base)


if __name__ == '__main__':
    if Path(sys.argv[0]).name == OMARCHY_CHROME_LAUNCHER:
        launch('chrome', sys.argv[1:] or ['--new-window'], omarchy=True)
    elif sys.argv[1:2] == ['--install'] and len(sys.argv) == 5:
        print(stage(int(sys.argv[2]), None if sys.argv[3] == '-' else Path(sys.argv[3]), sys.argv[4]))
    elif sys.argv[1:2] == ['--launch'] and len(sys.argv) >= 3 and sys.argv[2] in BROWSERS:
        launch(sys.argv[2], sys.argv[3:])
    else:
        raise SystemExit('Expected --install or --launch')
