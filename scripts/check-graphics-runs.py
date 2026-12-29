#!/usr/bin/env python3
"""Check original SectionFS diagnostic directories for desktop lifecycle coverage."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import uuid


def require(value, reason):
    if not value:
        raise ValueError(reason)


def read(path):
    require(not path.is_symlink() and path.is_file(), f'Missing or indirect receipt {path.name}')
    return json.loads(path.read_bytes())


def check_presentation(lines):
    # The normal log filter only emits the first successful FRAME per session.
    # A new swapchain must produce its own ACTIVE marker after each handoff.
    first = False
    pending = False
    expected = None
    active = []
    conflicts = 0
    for line in lines:
        _, marker, event = line.partition('vkr: WSX_')
        if not marker:
            continue
        if event.startswith('PRESENT_REJECT:'):
            raise ValueError('Rejected presentation')
        if event.startswith('PRESENT_DEFER: reason=native_window_in_use '):
            conflicts += 1
            pending = True
        if event.startswith('SWAPCHAIN_HANDOFF:'):
            handoff = re.fullmatch(r'SWAPCHAIN_HANDOFF: previous=([1-9]\d*) next=([1-9]\d*) result=0', event)
            require(handoff and not pending, 'Unconfirmed swapchain handoff')
            if active:
                require(int(handoff[1]) == active[-1], 'Swapchain owner mismatch')
            expected = int(handoff[2])
            pending = True
        if event.startswith('PRESENT_OPEN:'):
            require(re.fullmatch(r'PRESENT_OPEN: resource=[1-9]\d* result=0', event),
                    'Presenter failed to open')
            pending = True
        if event.startswith('SWAPCHAIN_ACTIVE:'):
            ready = re.fullmatch(r'SWAPCHAIN_ACTIVE: context=([1-9]\d*) resource=[1-9]\d* '
                                 r'width=[1-9]\d* height=[1-9]\d* source_complete=1', event)
            require(ready and pending and (expected is None or int(ready[1]) == expected),
                    'Unexpected active swapchain')
            active.append(int(ready[1]))
            expected = None
            pending = False
        if re.fullmatch(r'PRESENT_FRAME: resource=[1-9]\d* result=0', event):
            first = True
            # Older renderers emit no per-swapchain receipt. Accept a single
            # successful session only if there is no outstanding handoff.
            if not active and not conflicts and expected is None:
                pending = False
    require(first and not pending and expected is None, 'No successful presentation after window acquisition')
    return active


def check_patterns(receipt, native):
    require(all(receipt[k] == native[k] for k in ('instance', 'pid', 'creation_filetime')),
            'Window evidence identity mismatch')
    require(receipt['suite'] == 'all' and receipt['passed'] is True and
            all(receipt[k] == list(range(6)) and all(type(i) is int for i in receipt[k])
                for k in ('patterns', 'markers')) and
            receipt['points_per_pattern'] == 9 and receipt['observations_per_pattern'] == 2,
            'Missing visible KMS or WSI samples')


def check_probes(kms, x11, instance, kernel):
    for field in ('instance', 'kernel', 'card', 'render', 'nodes'):
        require(kms[field] == x11[field], 'Different probe sessions or devices')
    require(kms['instance'] == instance and kms['kernel'] == kernel and
            re.fullmatch(r'/dev/dri/card[0-9]+', kms['card']) and
            re.fullmatch(r'/dev/dri/renderD[0-9]+', kms['render']) and
            kms['nodes'] == ['226:' + kms['card'][len('/dev/dri/card'):],
                             '226:' + kms['render'][len('/dev/dri/renderD'):]] and
            int(kms['nodes'][0][4:]) < 64 and int(kms['nodes'][1][4:]) >= 128, 'Invalid probe identity')
    lines = {}
    hashes = {}
    for stage, record, names in [('kms', kms, ['dumb', 'gbm-share', 'vulkan-dmabuf', 'cpu-scanout']),
                                 ('x11', x11, ['dri3', 'vulkan-xcb'])]:
        require(record['stage'] == stage and [p['name'] for p in record['probes']] == names,
                'Missing or unordered probe')
        for probe in record['probes']:
            require(type(probe['status']) is int and probe['status'] == 0 and
                    re.fullmatch('[0-9a-f]{64}', probe['sha256']) and
                    isinstance(probe['lines'], list) and
                    all(isinstance(line, str) and 'FAIL' not in line for line in probe['lines']),
                    'Failed or unidentified probe')
            lines[probe['name']] = probe['lines']
            hashes[probe['name']] = probe['sha256']
    require(lines['dumb'] == ['PASS dumb/fb/prime ' + size for size in ['32x32', '257x129', '1920x1080']],
            'Incomplete DRM framebuffer coverage')
    require(len(lines['gbm-share']) == 1 and re.fullmatch(
        r'PASS GBM shared modifier=0x7f57535800000001 stride=[1-9]\d*', lines['gbm-share'][0]),
        'No shared GBM image')
    dma = lines['vulkan-dmabuf']
    require(len(dma) == 12 and dma[0].startswith('Producer ') and len(dma[0]) > len('Producer ') and
            dma[1] == 'Consumer ' + dma[0][len('Producer '):], 'Vulkan device mismatch')
    expected = [(fmt, w, h) for fmt in (44, 37, 50, 43, 97) for w, h in ((257, 129), (1005, 1015))]
    for row, (fmt, w, h) in zip(dma[2:], expected):
        pitch = w * (8 if fmt == 97 else 4)
        require(re.fullmatch(f'PASS DMA-BUF format={fmt} {w}x{h} modifier=7f57535800000001 '
                             f'pitch={pitch} sync=(fd|signalled) bytes={pitch * h} after_producer_free=1', row),
                'Incomplete external image readback')
    cpu = lines['cpu-scanout']
    require(len(cpu) == 4 and cpu[-1] ==
            'PASS CPU modeset, 2 DIRTYFB, 32 page flips with exclusive FLUSH acknowledgements',
            'Incomplete CPU scanout')
    sizes = [re.fullmatch(rf'KMS pattern={i} frame={frame} size=([1-9]\d*x[1-9]\d*)', cpu[i])
             for i, frame in enumerate((0, 2, 34))]
    require(all(sizes) and len({m[1] for m in sizes}) == 1, 'Invalid KMS pattern sequence')
    dri = lines['dri3']
    require(len(dri) == 2 and dri[0] in [f'DRI3 opened={node} expected render={kms["nodes"][1]}'
                                         for node in kms['nodes']] and
            re.fullmatch(r'PASS DRI3 1\.[2-9]\d* pixmap write/read and GBM reimport '
                         r'modifier=7f57535800000001 stride=[1-9]\d*', dri[1]), 'Missing DRI3 exchange')
    wsi = lines['vulkan-xcb']
    device = re.fullmatch(r'WSI GPU=(.+) vendor=[0-9a-f]+ device=[0-9a-f]+ driver=(.+)', wsi[0]) if wsi else None
    require(len(wsi) == 7 and device and dma[0] == f'Producer {device[1]} {device[2]}' and
            [wsi[i] for i in (2, 3, 5)] == [f'WSI pattern={phase} XCB samples=9' for phase in (3, 4, 5)] and
            wsi[-1] == 'PASS Vulkan XCB WSI 32 presents, resize and 27 verified XCB samples',
            'Incomplete WSI coverage')
    swaps = [re.fullmatch(rf'WSI swapchain=([1-9]\d*x[1-9]\d*) images=[1-9]\d* recreated={i}', wsi[j])
             for i, j in enumerate((1, 4))]
    require(all(swaps) and swaps[0][1] != swaps[1][1], 'Missing WSI resize')
    return dict(binaries=hashes, image_readbacks=len(expected), sync_fds=sum(' sync=fd ' in row for row in dma),
                driver=dma[0][len('Producer '):], swapchains=[m[1] for m in swaps])


def inspect(directory, patterns=False, probes=False):
    def record(name):
        return read(directory / (name + '.json'))

    native = record('native')
    instance = str(uuid.UUID(native['instance']))
    require(uuid.UUID(instance).int, 'Empty session identity')
    adapter = record('guest-adapter')
    prepared = record('prepared')
    state = record('state')
    detail = state['detail']
    require(state['phase'] == detail['phase'] == 'first_frame_observed', 'No first frame')
    require(prepared['prepared'] is True and prepared['instance'] == adapter['instance'] == instance
            and detail['native']['instance'] == native['instance']
            and detail['native']['creation_filetime'] == native['creation_filetime']
            and detail['native']['pid'] == native['pid'], 'Session identity mismatch')
    runtime = record('wsx-runtime')
    distro = runtime['distribution']
    require(distro == record('registration')['name'] == detail['registration'], 'Registration mismatch')
    vk = record('graphics-adapter-diagnostics')['selected_adapter']['vulkan']
    require(all(vk[key] == runtime[key] for key in ('device_uuid', 'driver_uuid', 'node_mask')),
            'Graphics adapter mismatch')
    kernel = record('preflight')['kernel']
    require(detail['kernel_crc_verified'] is True and kernel['symbol_crc_compatibility_admitted'] is True,
            'Kernel checks failed')
    files = record('module-group/module-group')['files']
    require(files.keys() == kernel['modules'].keys() and 'virtio-gpu.ko' in files,
            'Module group differs from preflight')
    for name, item in files.items():
        require(name in {'virtio-gpu.ko', 'drm_kms_helper.ko', 'virtio_msg.ko',
                         'virtio_dma_buf.ko', 'wsx_sectionfs.ko'}, 'Unexpected module')
        path = directory / 'module-group' / name
        checked = kernel['modules'][name]
        require(not path.is_symlink() and path.is_file() and path.stat().st_size == item['bytes']
                and hashlib.sha256(path.read_bytes()).hexdigest() == item['sha256'] == checked['sha256']
                and checked['mismatches'] == [] and checked['unobserved'] == [], 'Unverified module')
    log = directory / f'wsx-native-{{{instance}}}.log'
    require(not log.is_symlink() and log.is_file(), 'Missing native log')
    lines = log.read_text(encoding='utf-8').splitlines()
    starts = [line for line in lines if line.startswith('WSX_NATIVE: SectionFS protocol-v2 session=')]
    require(len(starts) == 1 and starts[0].split('session=')[1].split()[0] == '{' + instance + '}',
            'Native log identity mismatch')
    summary = check_retirement(lines, instance)
    presenters = check_presentation(lines)
    if patterns or probes:
        check_patterns(record('window-patterns'), native)
        require(len(set(presenters)) >= 2, 'No confirmed switch between CPU and compositor contexts')
    monitor = detail['display']['guest']['monitor']
    require(detail['display']['display_fitted'] is True and monitor['width'] > 0 and monitor['height'] > 0,
            'No fitted display')
    return dict(instance=instance, distro=distro, desktop=adapter['implementation'],
                gpu=vk['name'], vendor=vk['vendor_id'], device=vk['device_id'],
                kernel=kernel['kernel'], module=files['virtio-gpu.ko']['sha256'],
                guest=adapter['sha256'], width=monitor['width'], height=monitor['height'],
                resources=summary['retired'], presenters=presenters, patterns_checked=patterns or probes,
                probes=check_probes(record('gpu-kms'), record('gpu-x11'), instance, kernel['kernel'])
                if probes else None)


def check_retirement(lines, instance):
    final = f'WSX_NATIVE: SectionFS retired instance={instance} guest=closed gpu=drained broker=closed'
    receipts = [i for i, line in enumerate(lines) if line.startswith('{"created":')]
    require(len(receipts) == 1 and lines.count(final) == 1 and receipts[0] < lines.index(final),
            'Missing or ambiguous resource retirement')
    require(not any(line.startswith(('SectionFS drain ', 'WSX_NATIVE: entry failed',
                                     'WSX_NATIVE: SectionFS retirement unconfirmed')) for line in lines),
            'Failed drain')
    receipt = json.loads(lines[receipts[0]])
    require(receipt['released'] is True and type(receipt['created']) is int
            and type(receipt['retired']) is int and receipt['created'] == receipt['retired'] > 0,
            'Outstanding graphics resources')
    return receipt


def coverage(rows, required):
    require(len({r['instance'] for r in rows}) == len(rows), 'Duplicate session')
    missing = []
    for case in required:
        require(set(case) == {'distro', 'desktop', 'vendor', 'device', 'kernel', 'module', 'guest'}
                and all(re.fullmatch('[a-f0-9]{64}', case[key]) for key in ('module', 'guest')),
                'Invalid matrix case')
        if not any(all(row[k] == value for k, value in case.items()) for row in rows):
            missing.append(case)
    return missing


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directories', nargs='+', type=Path)
    parser.add_argument('--patterns', action='store_true', help='Require independent KMS and WSI client samples')
    parser.add_argument('--probes', action='store_true', help='Require the Guest probe suites and client samples')
    parser.add_argument('--matrix', type=Path, help='JSON array of required release cases')
    args = parser.parse_args()
    try:
        cases = read(args.matrix) if args.matrix else []
        require(not args.matrix or isinstance(cases, list) and cases, 'Empty matrix')
        runs = [inspect(d, args.patterns, args.probes) for d in args.directories]
        gaps = coverage(runs, cases)
        print(json.dumps({'scope': 'first frame, display fit and resource retirement',
                          'matrix_checked': bool(cases), 'runs': runs, 'missing': gaps}, indent=2))
        raise SystemExit(1 if gaps else 0)
    except (KeyError, TypeError, ValueError, OSError) as exc:
        parser.error(str(exc))
