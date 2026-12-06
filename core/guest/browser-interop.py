#!/usr/bin/env python3
"""Stage a WSX Venus ICD and launch native Chromium-family browsers."""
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
FEATURE = 'ForceEnableWebGpuInterop'
COMPONENTS = ('libvulkan_virtio.so', 'virtio_icd.json')
BROWSERS = {
    'chrome': ('Google Chrome', 'google-chrome', ('google-chrome-stable', 'google-chrome')),
    'chromium': ('Chromium', 'chromium', ('chromium', 'chromium-browser')),
}


def replace(path, data):
    with NamedTemporaryFile(dir=path.parent, delete=False) as stream:
        temporary = Path(stream.name)
        try:
            stream.write(data)
            stream.close()
            temporary.replace(path)
        finally:
            temporary.unlink(missing_ok=True)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def find_browser(kind):
    _, _, names = BROWSERS[kind]
    return next((Path('/usr/bin') / name for name in names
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
    if os.uname().machine != 'x86_64':
        return 'unsupported-architecture'
    account = pwd.getpwuid(uid)
    launcher = Path(__file__).read_bytes()
    manifest = json.loads((package / 'build-manifest.json').read_bytes())
    if manifest.get('mesa_version') != '26.3.1' or set(manifest.get('files', [])) != set(COMPONENTS):
        raise ValueError('Invalid Venus ICD manifest')
    files = {}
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
    apps = data / 'applications'
    apps.mkdir(parents=True, exist_ok=True)
    marker = 'X-WSX-Browser-Interop=true'
    # The Desktop Entry Exec grammar does not use shell quoting.
    quoted = str(script).replace('\\', '\\\\').replace('"', '\\"').replace('`', '\\`').replace('$', '\\$').replace('%', '%%')
    for kind, (label, icon, names) in BROWSERS.items():
        entry = apps / f'wsx-{kind}-vulkan.desktop'
        if entry.exists() and marker not in entry.read_text().splitlines():
            continue
        browser = find_browser(kind) or Path('/usr/bin') / names[0]
        replace(entry, ('[Desktop Entry]\nType=Application\n'
                        f'Name={label} (WSX)\n'
                        'Comment=Launch with the WSX Vulkan runtime\n'
                        f'Exec=/usr/bin/python3 -I "{quoted}" --launch {kind} %U\n'
                        f'TryExec={browser}\nIcon={icon}\nCategories=Network;WebBrowser;\n'
                        f'{marker}\n').encode())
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


def adapted_launch(kind, browser, base):
    directory = Path(__file__).resolve().parent
    base = os.environ.copy()
    pinned_instance = (directory / 'instance').read_text().strip()
    session = subprocess.run(['/usr/bin/systemctl', '--user', 'show-environment'],
                             capture_output=True, text=True, timeout=5)
    session_vars = session.stdout.splitlines()
    admitted = (session.returncode == 0
                and f'WSX_DESKTOP_INSTANCE={pinned_instance}' in session_vars
                and any(line.startswith('WAYLAND_DISPLAY=') for line in session_vars))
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
    sandbox_package = (browser.resolve().is_relative_to('/snap') or
                       b'/snap/bin/' in wrapper or b'snap run ' in wrapper or
                       browser.name == 'chromium-browser')
    if sandbox_package:
        return None
    proc = subprocess.run([browser, '--version'], capture_output=True, text=True, timeout=5)
    version = re.match(r'(?:Google Chrome|Chromium) (\d+)\.\d+', proc.stdout.strip())
    if (adapted and admitted and version and int(version[1]) >= 158
            and (directory / 'virtio_icd.json').is_file()
            and loadable(directory / 'libvulkan_virtio.so')):
        env = dict(base, VK_DRIVER_FILES=str(directory / 'virtio_icd.json'),
                   WSX_VENUS_OPAQUE_SEMAPHORE='1', WSX_VENUS_PROBE_OPTIMAL_OPAQUE_IMAGE='1',
                   WSX_VENUS_PROBE_CANVAS_ALIAS='1', WSX_VENUS_PROBE_ZINK_CANVAS='1')
        # The installed wrapper already supplies its own non-feature flags.
        flags_to_pass = adapted if omarchy_wrapper else adapted[-1:]
        if ozone is None:
            flags_to_pass.append('--ozone-platform=wayland')
        return executable, flags_to_pass, env
    return None


def launch(kind, urls):
    if os.geteuid() == 0:
        raise ValueError('The browser must run as the desktop user')
    if any(url.startswith('-') for url in urls):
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
    if sys.argv[1:2] == ['--install'] and len(sys.argv) == 5:
        print(stage(int(sys.argv[2]), Path(sys.argv[3]), sys.argv[4]))
    elif sys.argv[1:2] == ['--launch'] and len(sys.argv) >= 3 and sys.argv[2] in BROWSERS:
        launch(sys.argv[2], sys.argv[3:])
    else:
        raise SystemExit('Expected --install or --launch')
