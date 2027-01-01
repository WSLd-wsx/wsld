#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pin a planned SectionFS test matrix to an unpacked Community bundle."""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import platform
import re
import runpy
import struct
import subprocess
import tarfile
import tempfile

checks = runpy.run_path(str(Path(__file__).with_name('check-graphics-runs.py')))
require = checks['require']
MODULES = {'drm_kms_helper.ko', 'virtio_dma_buf.ko', 'virtio-gpu.ko',
           'virtio_msg.ko', 'wsx_sectionfs.ko'}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def local(root, name):
    require(isinstance(name, str) and re.fullmatch('[A-Za-z0-9][A-Za-z0-9_.-]*', name),
            'Invalid artifact name')
    path = root / name
    require(not path.is_symlink() and path.is_file(), f'Missing or indirect artifact {name}')
    return path


def manifest(root, name, fields):
    raw = local(root, name).read_bytes()
    data = json.loads(raw)
    require(all(data[k] == v for k, v in fields.items()), f'Unexpected declaration in {name}')
    files = data['files']
    require(isinstance(files, dict) and files, 'Empty artifact inventory')
    if name == 'component-manifest.json':
        require({'wsx-native-host.exe', 'libvirglrenderer-1.dll', 'wsx-sectionfs-owner',
                 'wsx-sectionfs-broker', 'wsx-sectionfs-relay'} <= files.keys()
                and 'sectionfs-v1' in data['native_capabilities'], 'Incomplete SectionFS runtime')
    else:
        require('wsx-guest' in files or 'wsx-guest.py' in files, 'Missing Guest adapter')
    for filename, entry in files.items():
        path = local(root, filename)
        with path.open('rb') as stream:
            require(path.stat().st_size == entry['bytes'] > 0 and
                    hashlib.file_digest(stream, 'sha256').hexdigest() == entry['sha256'],
                    f'Component mismatch: {filename}')
    return digest(raw)


def modules(root, version, inventory=None):
    index = checks['read'](root / 'index.json')
    matches = [row for row in index['modules'] if row['kernel_version'] == version]
    require(index['schema_version'] == 1 and len(matches) == 1, 'Missing or ambiguous kernel build')
    row = matches[0]
    path = local(root, row['archive'])
    require(path.stat().st_size == row['bytes'] <= 64 * 1024 * 1024, 'Invalid module archive size')
    raw = path.read_bytes()
    require(digest(raw) == row['sha256'], 'Module archive mismatch')
    files = {}
    payloads = {}
    with tarfile.open(fileobj=io.BytesIO(raw), mode='r:gz') as archive:
        for item in archive:
            require(item.name in MODULES and item.name not in files and item.isfile()
                    and 0 < item.size <= 64 * 1024 * 1024, 'Unexpected module archive member')
            data = archive.extractfile(item).read()
            if item.name == 'wsx_sectionfs.ko':
                require(b'wsx_sectionfs_abi=1\0' in data, 'Missing SectionFS ABI marker')
            files[item.name] = dict(bytes=len(data), sha256=digest(data))
            if inventory is not None:
                payloads[item.name] = data
    require(files.keys() == MODULES, 'Incomplete SectionFS group')
    group = dict(schema_version=1, owner_configuration_abi=3, files=files)
    raw_group = json.dumps(group, sort_keys=True, separators=(',', ':')).encode()
    pin = digest(raw_group)
    if inventory is not None:
        guest = Path(__file__).resolve().parents[1] / 'core/guest'
        verify = runpy.run_path(str(guest / 'module-group.py'))['verify']
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            (directory / 'module-group.json').write_bytes(raw_group)
            for filename, data in payloads.items():
                (directory / filename).write_bytes(data)
            details = verify(directory, pin, guest / 'module-reuse.py')
        notes = set()
        for filename, entry in details['files'].items():
            note = bytes.fromhex(entry['build_note'])
            namesz, size, kind = struct.unpack_from('<III', note)
            require(namesz == 4 and kind == 3 and size > 0 and len(note) == 16 + (size + 3) // 4 * 4,
                    'Malformed module build note')
            identity = note[16:16 + size].hex()
            require(identity not in notes, 'Duplicate module build identity')
            notes.add(identity)
            entry.update(build_id=identity, module_name=filename[:-3].replace('-', '_'))
        inventory[version] = details
    return dict(module=files['virtio-gpu.ko']['sha256'], module_group=pin)


def launcher_catalogs(image):
    """Offline pairing check for the two JSON catalogs embedded by Core.

    This detects stale build inputs. The launcher still enforces admission.
    """
    found = {}

    def unique(pairs):
        result = dict(pairs)
        require(len(result) == len(pairs), 'Duplicate launcher catalog field')
        return result

    decoder = json.JSONDecoder()
    for match in re.finditer(rb'\{\s*"(?:schema_version|adapters|bundles)"\s*:', image):
        # One character per byte keeps the end offset exact even when the
        # following executable bytes are not UTF-8.
        raw = image[match.start():match.start() + 65536]
        try:
            candidate, end = decoder.raw_decode(raw.decode('latin1'))
        except (ValueError, RecursionError):
            continue
        for name, field, limit in [('bundles', 'mode', 2), ('adapters', 'implementation', 256)]:
            if name not in candidate:
                continue
            data = json.loads(raw[:end].decode('utf-8'), object_pairs_hook=unique)
            require(name not in found and set(data) == {'schema_version', name} and
                    type(data['schema_version']) is int and data['schema_version'] == 1 and
                    isinstance(data[name], list) and 0 < len(data[name]) <= limit,
                    f'Invalid or ambiguous launcher {name} catalog')
            pins = set()
            for entry in data[name]:
                require(isinstance(entry, dict) and set(entry) == {field, 'manifest_sha256'} and
                        isinstance(entry[field], str) and isinstance(entry['manifest_sha256'], str) and
                        re.fullmatch('[0-9a-f]{64}', entry['manifest_sha256']) and
                        re.fullmatch('[a-z][a-z0-9-]{0,63}', entry[field]),
                        f'Invalid launcher {name} entry')
                if name == 'bundles':
                    require(entry[field] in ('zero-copy', 'staging-copy') and
                            all(key != entry[field] for key, _ in pins), 'Invalid launcher runtime mode')
                pins.add((entry[field], entry['manifest_sha256']))
            require(len(pins) == len(data[name]), f'Duplicate launcher {name} entry')
            found[name] = pins
    require(set(found) == {'bundles', 'adapters'}, 'Missing launcher runtime or adapter catalog')
    return found


def prepare(root, plan, probe_dir=None, inventory=None):
    require(isinstance(plan, list) and plan, 'Empty test plan')
    executable = local(root, 'wsld.exe')
    require(executable.stat().st_size > 0, 'Empty launcher')
    image = executable.read_bytes()
    launcher = digest(image)
    catalogs = launcher_catalogs(image)
    runtime = manifest(root / 'graphics/product/zero-copy', 'component-manifest.json',
                       dict(kind='wsx-native-runtime', schema_version=1, mode='zero-copy',
                            owner_configuration_abi=3))
    require(('zero-copy', runtime) in catalogs['bundles'], 'Launcher does not pin this zero-copy runtime')
    for alias in ('wsx.exe', 'wsxdesk.exe'):
        if (root / alias).exists() or (root / alias).is_symlink():
            require(local(root, alias).read_bytes() == image, f'{alias} differs from wsld.exe')
    groups, guests, cases = {}, {}, []
    binaries = {}
    for item in plan:
        require(isinstance(item, dict) and not {'runtime', 'guest', 'module', 'module_group',
                                               'probe_sha256', 'observer_sha256', 'launcher_sha256'} & item.keys(),
                'Plan must not supply artifact hashes')
        case = item.copy()
        if probe_dir is not None:
            names = checks['probe_names'](case)
            for name in names:
                if name not in binaries:
                    path = local(probe_dir, name)
                    require(path.stat().st_size > 0, f'Empty probe {name}')
                    with path.open('rb') as stream:
                        binaries[name] = hashlib.file_digest(stream, 'sha256').hexdigest()
            if names:
                case['probe_sha256'] = {name: binaries[name] for name in names}
            observers = checks['observer_names'](case)
            if observers:
                scripts = Path(__file__).resolve().parents[1] / 'integration/graphics-kms'
                case['observer_sha256'] = {name: digest(local(scripts, name).read_bytes()) for name in observers}
        desktop = case['desktop']
        require(re.fullmatch('[a-z][a-z0-9-]{0,63}', desktop), 'Invalid desktop')
        version = case.pop('kernel_version')
        if version not in groups:
            groups[version] = modules(root / 'kernel-modules', version, inventory)
        if desktop not in guests:
            guests[desktop] = manifest(root / 'guest-adapters' / desktop, 'manifest.json',
                                       dict(kind='wsx-guest-adapter', implementation=desktop, protocol_major=2))
            require((desktop, guests[desktop]) in catalogs['adapters'],
                    f'Launcher does not pin this {desktop} adapter')
        cases.append(dict(case, launcher_sha256=launcher, guest=guests[desktop], runtime=runtime, **groups[version]))
    checks['coverage']([], cases)
    return cases


def schedule(cases):
    """Describe isolated sessions. Device admission remains with the executor."""
    checks['coverage']([], cases)
    jobs = []
    for case in cases:
        require(not checks['probe_names'](case) or case.get('probe_sha256'),
                'Schedule requires --probe-dir for probe cases')
        require(not checks['observer_names'](case) or case.get('observer_sha256'),
                'Schedule requires --probe-dir for observer cases')
        needs = set(case.get('required_probes', []))
        kms = bool(checks['KMS_FIELDS'] & case.keys())
        inferred = set()
        if any(name.startswith('direct-') for name in needs):
            inferred.add('direct')
        if 'damage' in needs:
            inferred.add('pan')
        if 'gbm-linear-plane' in needs:
            inferred.add('channels')
        require(len(inferred) <= 1, 'Conflicting KMS suites, split the case')
        suites = case.get('kms_suites', list(inferred) or ['standard' if kms else None])
        if 'damage' in needs:
            require(suites == ['pan'], 'Damage requires a separate pan case')
        common = needs & {'layouts', 'delayed', 'gbm-implicit', 'gbm-rgb30', 'gbm-implicit-rgb30'}
        if 'linear' in case.get('required_layouts', []) or 'gbm-linear-plane' in needs:
            common.add('linear')
        if (needs & {'gbm-fb-replay', 'gbm-linear-first'} and suites != ['channels']
                and not any(name.startswith('gbm-') for name in common)):
            common.add('gbm-rgb30')
        if needs & {'direct-early-import', 'direct-late-import', 'direct-after-exit', 'direct-native-replay'}:
            common.add('direct-after-exit')
        if 'direct-imported' in needs:
            common.add('direct-imported')
        if 'direct-late-import' in needs:
            common.add('direct-late-import')
        sessions = []
        for suite in suites:
            stages = []
            session = dict(stages=stages, repetitions=case.get('min_runs', 1))
            if kms:
                flags = sorted(common | ({suite} if suite != 'standard' else set()))
                stages.append(['kms', *('--' + name for name in flags)])
                stages.append(['x11', '--firefox', '<absolute-firefox-path>'] if 'firefox' in needs else ['x11'])
                pattern = 'rgb30' if suite == 'direct-rgb30' else suite
                session['window_suite'] = pattern if pattern in ('rgb30', 'unorm16', 'rgb4444', 'rgb5551') else 'all'
            if case.get('wayland'):
                stages.append(['wayland'])
            sessions.append(session)
        jobs.append(dict(case=case, sessions=sessions))
    return jobs


def verify_kit(directory, cases, probe_dir, kernel=None, device_uuid=None):
    """Verify the entire saved kit before selecting any jobs for a machine."""
    require(probe_dir is not None, 'Kit verification requires --probe-dir')
    jobs = schedule(cases)
    for name, expected in [('cases.json', cases), ('schedule.json', jobs)]:
        saved = checks['read'](local(directory, name))
        # Do not let JSON booleans compare equal to numeric stage counts.
        require(json.dumps(saved, sort_keys=True) == json.dumps(expected, sort_keys=True),
                f'Stale or mismatched {name}')
    observers = {name: pin for case in cases for name, pin in case.get('observer_sha256', {}).items()}
    for name, pin in observers.items():
        require(digest(local(probe_dir, name).read_bytes()) == pin, f'Staged observer mismatch: {name}')
    if kernel is not None:
        jobs = [job for job in jobs if job['case']['kernel'] == kernel]
        require(jobs, 'No session matches the requested kernel')
    if device_uuid is not None:
        jobs = [job for job in jobs if job['case'].get('device_uuid') == device_uuid]
        require(jobs, 'No session matches the requested GPU UUID')
    return jobs


def remaining_jobs(jobs, directories):
    """Reinspect original receipts and reduce only the selected session counts."""
    cases = [job['case'] for job in jobs]
    checks['release_matrix'](cases)
    matrix_probes = any(checks['KMS_FIELDS'] & case.keys() for case in cases)
    rows = []
    for directory in directories:
        try:
            rows.append(checks['inspect_matrix_run'](directory, matrix_probes, release=True))
        except (KeyError, TypeError, ValueError, OSError) as exc:
            raise ValueError(f'Invalid release evidence in {directory.name}: {exc}') from exc

    ordinary, witnessed = [], []
    missing = checks['coverage'](rows, cases, ordinary)
    checks['desktop_gaps'](rows, cases, witnessed)

    def stack(case):
        return tuple(case[k] for k in checks['STACK_FIELDS'])

    # Finish collecting the desktop repetitions first. Until then the desktop
    # gate cannot credit even a fully exercised KMS path on that stack.
    awaiting_desktop = {stack(case) for case in missing if case.get('desktop_processes')}
    pending = []
    for job, raw, paired in zip(jobs, ordinary, witnessed, strict=True):
        case = job['case']
        progress = raw if stack(case) in awaiting_desktop else paired
        sessions = []
        for suite, session in zip(case.get('kms_suites', ['session']), job['sessions'], strict=True):
            remaining = progress[suite]['remaining']
            if remaining:
                sessions.append(dict(session, repetitions=remaining))
        if sessions:
            pending.append(dict(job, sessions=sessions))
    return pending


def adapter_jobs(jobs, report, kernel):
    vk = checks['matched_adapter'](report)['vulkan']
    pins = dict(checks['vulkan_identity'](vk), vendor=vk['vendor_id'], device=vk['device_id'], kernel=kernel)
    for key, value in pins.items():
        jobs = [job for job in jobs if job['case'].get(key) == value]
        require(jobs, f'No matching session for {key}={value}')
    return jobs


def local_wsl_jobs(root, jobs):
    """Explicitly execute the verified kit's read-only Windows inventory commands."""
    kernel = platform.release()
    require(platform.system() == 'Linux' and 'microsoft' in kernel.lower(), 'Expected a WSL kernel')
    launcher = local(root, 'wsld.exe').resolve()
    pin = jobs[0]['case']['launcher_sha256']
    env = {k: v for k, v in os.environ.items() if not k.startswith('VK_')}

    def query(*args):
        require(digest(launcher.read_bytes()) == pin, 'Launcher changed during inventory')
        data = subprocess.check_output([launcher, *args], env=env, timeout=30)
        require(digest(launcher.read_bytes()) == pin, 'Launcher changed during inventory')
        require(0 < len(data) <= 1024 * 1024, 'Invalid adapter inventory size')
        return json.loads(data)

    with tempfile.TemporaryDirectory(prefix='wsx-inventory-') as tmp:
        inputs = []
        for kind in ('display', 'vulkan'):
            path = Path(tmp) / (kind + '.json')
            path.write_text(json.dumps(query('--internal-graphics-identity', kind)), encoding='utf-8')
            inputs.append(subprocess.check_output(['wslpath', '-w', path], text=True, timeout=10).strip())
        report = query('graphics', 'diagnose-adapter', *inputs)
    return adapter_jobs(jobs, report, kernel)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('bundle', type=Path)
    parser.add_argument('plan', type=Path)
    parser.add_argument('--probe-dir', type=Path, help='Pin KMS/X11 and Wayland probe executables')
    parser.add_argument('--full-kms', action='store_true', help='Require every KMS suite per release target')
    parser.add_argument('--release', action='store_true',
                        help='Check release identity, standard account and companion desktop requirements')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--module-inventory', action='store_true',
                      help='Report offline module build notes per planned package without loading modules')
    mode.add_argument('--schedule', action='store_true', help='Print offline session plans instead of the evidence matrix')
    mode.add_argument('--verify-kit', type=Path, help='Check saved cases.json, schedule.json and staged observers')
    parser.add_argument('--resume-from', type=Path, nargs='+', metavar='DIRECTORY',
                        help='Recheck release receipts and show only outstanding sessions')
    parser.add_argument('--kernel', help='Select an exact kernel release after verifying the kit')
    source = parser.add_mutually_exclusive_group()
    source.add_argument('--device-uuid', help='Select jobs pinned to this Vulkan device UUID (32 lowercase hex digits)')
    source.add_argument('--adapter-report', type=Path, help='Match an existing Windows adapter report and --kernel')
    source.add_argument('--local-wsl', action='store_true',
                        help='Run trusted bundle wsld.exe inventory and match the current WSL kernel')
    args = parser.parse_args()
    try:
        inventory = {} if args.module_inventory else None
        cases = prepare(args.bundle, checks['read'](args.plan), args.probe_dir, inventory)
        require(not args.full_kms or args.release, '--full-kms requires --release')
        if args.release:
            checks['release_matrix'](cases, full_kms=args.full_kms)
        require(not args.resume_from or (args.release and args.verify_kit),
                '--resume-from requires --release and --verify-kit')
        require(args.verify_kit or not (args.local_wsl or args.adapter_report or
                args.kernel is not None or args.device_uuid is not None), 'Selection requires --verify-kit')
        require(not args.local_wsl or args.kernel is None, '--local-wsl reads the running kernel')
        require(not args.adapter_report or args.kernel, '--adapter-report requires --kernel')
        if args.verify_kit:
            result = verify_kit(args.verify_kit, cases, args.probe_dir, args.kernel, args.device_uuid)
            if args.local_wsl:
                result = local_wsl_jobs(args.bundle, result)
            elif args.adapter_report:
                result = adapter_jobs(result, checks['read'](args.adapter_report), args.kernel)
            if args.resume_from:
                result = remaining_jobs(result, args.resume_from)
        else:
            result = schedule(cases) if args.schedule else cases
        print(json.dumps(inventory if args.module_inventory else result, indent=2))
    except (KeyError, TypeError, ValueError, OSError, EOFError, struct.error, tarfile.TarError, subprocess.SubprocessError) as exc:
        parser.error(str(exc))
