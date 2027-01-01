#!/usr/bin/env python3
"""Check original SectionFS diagnostic directories for desktop lifecycle coverage."""
import argparse
import hashlib
import json
from pathlib import Path, PureWindowsPath
import re
import runpy
import uuid


def require(value, reason):
    if not value:
        raise ValueError(reason)


def read(path):
    require(not path.is_symlink() and path.is_file(), f'Missing or indirect receipt {path.name}')
    return json.loads(path.read_bytes())


def check_input_attachment(lines, instance, pid, port):
    events = [(i, line) for i, line in enumerate(lines) if line.startswith('WSX_INPUT: ')]
    if not events:
        return False
    require(type(port) is int and 0 < port < 0xfffffffe and type(pid) is int and pid > 0,
            'Invalid input endpoint identity')
    require(len(events) == 3 and
            events[0][1] == f'WSX_INPUT: listening port={port + 1} owner={pid} instance={instance}' and
            events[1][1] == f'WSX_INPUT: associated instance={instance}',
            'Input endpoint failed or belongs to another session')
    window = re.fullmatch(r'WSX_INPUT: attached hwnd=((?:0[xX])?[0-9a-fA-F]{1,16})', events[2][1])
    require(window and int(window[1], 16) and
            any(line.startswith('{"created":') for line in lines[events[2][0] + 1:]),
            'Missing input window attachment before resource retirement')
    return True


def check_presentation(lines):
    # The normal log filter only emits the first successful FRAME per session.
    # A new swapchain must produce its own ACTIVE marker after each handoff.
    first = False
    pending = False
    expected = None
    active = []
    conflicts = 0
    for line in lines:
        if 'WSX_OPAQUE_REJECT:' in line:
            require('op=3 ' not in line and 'reason=descriptor_mismatch' not in line,
                    'Host rejected opaque scanout')
        _, marker, event = line.partition('vkr: WSX_')
        if not marker:
            continue
        if event.startswith('PRESENT_REJECT:'):
            raise ValueError('Rejected presentation')
        if event.startswith('PRESENT_DEFER: reason=native_window_in_use '):
            conflicts += 1
            pending = True
        if event.startswith('SWAPCHAIN_REBUILD:'):
            rebuild = re.fullmatch(r'SWAPCHAIN_REBUILD: context=([1-9]\d*) queue_idle=1', event)
            require(rebuild and active and not pending and int(rebuild[1]) == active[-1],
                    'Unconfirmed swapchain resize')
            expected = active[-1]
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


def check_release_queues(lines, suite):
    """Bind Guest release submissions to the presenter's first successful frame and both KMS selections."""
    formats = [58, 64, 64, 58] if suite['direct_rgb30'] else [44, 37, 37]
    retired = suite['direct_after_exit']
    imported = suite.get('direct_imported', False)
    link = creator = origin = None
    original_generations = set()
    identity = (r'resource=([1-9]\d*) epoch=([1-9]\d*) generation=([1-9]\d*) '
                r'format=([1-9]\d*) context=([1-9]\d*)')
    active = pending = producer = retired_frame = None
    reusable = False
    phase = completed = selections = 0
    seen = set()
    for line in lines:
        if line.startswith('WSX_SCANOUT_DISABLED:'):
            end = re.fullmatch('WSX_SCANOUT_DISABLED: ' + identity + r' completed=([1-9]\d{0,19}) presented=1', line)
            if imported:
                require(end and pending and link == (pending[0], end[5], pending[4]) and
                        end[1] == pending[0] and end[4] == pending[3] and end[2] != pending[1],
                        'Unverified imported scanout context')
                require(creator in (None, (end[2], end[5])), 'Changed allocation context')
                creator = (end[2], end[5])
                if not selections:
                    require(end[3] not in original_generations, 'Reused allocation generation')
                    original_generations.add(end[3])
                    origin = end.groups()[:5]
                link = None
            require(end and (origin if imported else pending) == end.groups()[:5] and completed < int(end[6]) < 2**64,
                    'Incomplete queue scanout or framebuffer replay')
            completed = int(end[6])
            selections += 1
            if selections == 2:
                phase += 1
                if phase == len(formats):
                    return True
                pending = active = retired_frame = None
                reusable = not retired and not suite['direct_multi_queue']
                selections = 0
            continue
        _, marker, event = line.partition('vkr: WSX_')
        if not marker:
            continue
        if event.startswith('SCANOUT_IMPORTED_CONTEXT:'):
            require(imported, 'Unexpected imported scanout in original producer run')
            alias = re.fullmatch(r'SCANOUT_IMPORTED_CONTEXT: resource=([1-9]\d*) creator=([1-9]\d*) importer=([1-9]\d*)', event)
            require(alias and alias[2] != alias[3] and link in (None, alias.groups()),
                    'Conflicting imported scanout identity')
            link = alias.groups()
        if event.startswith(('PRESENT_OPEN:', 'SWAPCHAIN_HANDOFF:', 'SWAPCHAIN_REBUILD:')):
            require(not pending, 'Presenter changed during framebuffer replay')
            active = retired_frame = None
            reusable = False
        if event.startswith('SWAPCHAIN_ACTIVE:'):
            swap = re.fullmatch(r'SWAPCHAIN_ACTIVE: context=([1-9]\d*) resource=([1-9]\d*) '
                                r'width=[1-9]\d* height=[1-9]\d* source_complete=1', event)
            require(swap and not pending, 'Invalid queue swapchain activation')
            active = swap.groups()
            reusable = False
        if event.startswith('RETIRED_FRAME:'):
            match = re.match('RETIRED_FRAME: ' + identity + ' ', event)
            require(retired and match and not pending, 'Unexpected retired producer')
            retired_frame = match.groups()
        if not event.startswith('RELEASE_QUEUE:'):
            continue
        record = re.fullmatch('RELEASE_QUEUE: ' + identity +
                              r' family=(0|[1-9]\d*) index=([01]) retired=([01])(?: device=([1-9]\d*))?( reused=1)?', event)
        require(record and not pending and
                (reusable if record[10] else active == (record[5], record[1])) and
                int(record[4]) == formats[phase] and int(record[6]) == suite['direct_queue_family'] and
                int(record[7]) == (1 - phase % 2 if suite['direct_multi_queue'] else 0) and
                int(record[8]) == retired,
                'Mismatched native release queue')
        pending = record.groups()[:5]
        if imported:
            # The renderer resolves the import before presenting. A later
            # acquisition cannot establish which context submitted this frame.
            require(link and (link[0], link[2]) == (record[1], record[5]),
                    'Missing import identity before queue release')
        if retired:
            require(not record[9] and retired_frame == pending and record[2] not in seen,
                    'Unverified retired queue')
            seen.add(record[2])
        else:
            current = (record[2], record[5], record[9])
            require(record[9] and producer in (None, current) and record[3] not in seen,
                    'Live queue switch changed device or reused an image')
            producer = current
            seen.add(record[3])
    raise ValueError('Missing native release queue presentation evidence')


def check_retired_frames(lines, rgb30, late_import=False):
    """Pair each original presenter with both completed KMS selections."""
    formats = [58, 64, 64, 58] if rgb30 else [44, 37, 37]
    epochs = set()
    active = pending = None
    detailed = None
    completed = disables = 0
    for line in lines:
        if line.startswith('WSX_SCANOUT_DISABLED:') and pending:
            disabled = re.fullmatch(r'WSX_SCANOUT_DISABLED: resource=([1-9]\d*) epoch=([1-9]\d*) '
                                    r'generation=([1-9]\d*) format=([1-9]\d*) context=([1-9]\d*) completed=([1-9]\d{0,19}) presented=1', line)
            require(disabled and disabled.groups()[:5] == pending and completed < int(disabled[6]) < 2**64,
                    'Unconfirmed retired scanout disable')
            completed = int(disabled[6])
            disables += 1
            if disables == 2:
                pending = None
                if len(epochs) == len(formats):
                    return True
            continue
        _, marker, event = line.partition('vkr: WSX_')
        if not marker:
            continue
        if event.startswith(('SWAPCHAIN_REBUILD:', 'SWAPCHAIN_HANDOFF:', 'PRESENT_OPEN:')):
            require(not pending, 'Presenter changed during retired framebuffer replay')
            active = None
        if event.startswith('SWAPCHAIN_ACTIVE:'):
            swap = re.fullmatch(r'SWAPCHAIN_ACTIVE: context=([1-9]\d*) resource=([1-9]\d*) '
                                r'width=[1-9]\d* height=[1-9]\d* source_complete=1', event)
            require(swap and not pending, 'Invalid retired swapchain receipt')
            active = swap.groups()
        if not event.startswith('RETIRED_FRAME:'):
            continue
        frame = re.fullmatch(r'RETIRED_FRAME: resource=([1-9]\d*) epoch=([1-9]\d*) '
                             r'generation=([1-9]\d*) format=([1-9]\d*)'
                             r'(?: context=([1-9]\d*) capture=(describe|release) first_free=(image|memory))? result=0',
                             event)
        require(not pending and frame and active and frame[1] == active[1] and frame[2] not in epochs and
                int(frame[4]) == formats[len(epochs)], 'Invalid retired Vulkan frame')
        if detailed is None:
            detailed = bool(frame[5])
        require(bool(frame[5]) == detailed, 'Mixed native replay evidence')
        if detailed:
            require(frame[5] == active[0] and frame[6] == ('release' if late_import else 'describe') and
                    frame[7] == ('image' if len(epochs) < 2 else 'memory'),
                    'Native capture or release order mismatch')
            pending = frame.groups()[:5]
            disables = 0
        else:
            require(not late_import, 'Missing native proof of late import')
        epochs.add(frame[2])
        active = None
        if not detailed and len(epochs) == len(formats):
            return False
    raise ValueError('Missing native scanout or framebuffer replay after producer exit')


def check_patterns(receipt, native, rgb30=False, lines=(), unorm16=False, word=None):
    require(all(receipt[k] == native[k] for k in ('instance', 'pid', 'creation_filetime')),
            'Window evidence identity mismatch')
    expected = [0, 1, 2, 6, 3, 4, 5] if rgb30 or unorm16 or word else list(range(6))
    require(word in (None, 'rgb4444', 'rgb5551') and sum(map(bool, (rgb30, unorm16, word))) <= 1,
            'Ambiguous visible framebuffer format')
    if receipt.get('passed') is False and receipt.get('markers') == expected:
        samples = receipt.get('samples')
        if (isinstance(samples, list) and samples and
                receipt.get('unavailable') == len(samples) and
                receipt.get('unavailable_reasons') == {'point-not-on-client': len(samples)} and
                all(isinstance(s, dict) and s.get('observed') == -2 for s in samples)):
            raise ValueError(f'Missing visible KMS or WSI samples: all {len(samples)} attempts '
                             'had a point outside the test window or obscured by another window')
    require(receipt['suite'] == (word or ('unorm16' if unorm16 else 'rgb30' if rgb30 else 'all')) and receipt['passed'] is True and
            all(receipt[k] == expected and all(type(i) is int for i in receipt[k])
                for k in ('patterns', 'markers')) and
            receipt['points_per_pattern'] == 9 and receipt['observations_per_pattern'] == 2,
            'Missing visible KMS or WSI samples')
    if not {'observer_sha256', 'first_present', 'first_resource'} & receipt.keys():
        return None
    digest = receipt['observer_sha256']
    validate_observers({'check-window-patterns.ps1': digest}, ['check-window-patterns.ps1'])
    first = next((match[1] for line in lines if (match := re.search(
        r'vkr: WSX_PRESENT_FRAME: resource=([1-9][0-9]*) result=0$', line))), None)
    require(type(receipt['first_resource']) is int and str(receipt['first_resource']) == first,
            'Window samples do not match the first native presentation')
    present = receipt['first_present']
    require(all(type(v) is int and v > 0 for v in (present, receipt['qpc_hz']))
            and isinstance(receipt['samples'], list), 'Invalid sampling clock')
    index = consecutive = unavailable = mismatches = 0
    marker = None
    last = present
    for sample in receipt['samples']:
        require(isinstance(sample, dict) and all(type(sample[k]) is int for k in
                ('expected', 'observed', 'marker', 'begin', 'end')), 'Invalid sample record')
        phase = sample['observed']
        require(index < len(expected) and sample['expected'] == expected[index] and -2 <= phase <= 8
                and last <= sample['begin'] <= sample['end'] and 0 < sample['marker'] <= sample['begin'],
                'Invalid window sample sequence')
        if marker is None:
            require(sample['marker'] <= present if index == 0 else sample['marker'] >= last,
                    'Unexpected window marker time')
            marker = sample['marker']
        require(marker == sample['marker'], 'Window marker changed during sampling')
        last = sample['end']
        unavailable += phase == -2
        mismatches += phase != -2 and phase != expected[index]
        consecutive = consecutive + 1 if phase == expected[index] else 0
        if consecutive == 2:
            index += 1
            consecutive = 0
            marker = None
    counts = receipt['mismatches']
    require(index == len(expected) and type(receipt['unavailable']) is int and receipt['unavailable'] == unavailable
            and isinstance(counts, dict) and all(type(n) is int and n > 0 for n in counts.values())
            and sum(counts.values()) == mismatches, 'Incomplete or inconsistent window samples')
    return digest


def check_firefox(receipt):
    suite = Path(__file__).resolve().parents[1] / 'integration/venus-webgpu'
    runner = suite / 'firefox-regression.py'
    hashes = receipt['hashes']
    require(isinstance(hashes, dict) and hashes.keys() == {'browser', 'page', 'runner'}
            and re.fullmatch('[a-f0-9]{64}', hashes['browser'])
            and hashes['runner'] == hashlib.sha256(runner.read_bytes()).hexdigest()
            and hashes['page'] == hashlib.sha256((suite / 'canvas-regression.html').read_bytes()).hexdigest(),
            'Unexpected Firefox test artifacts')
    verify = runpy.run_path(str(runner))['verify']
    reports = receipt['reports']
    require(isinstance(reports, dict) and reports.keys() == {'core', 'compatibility'}
            and all(verify(report, level) for level, report in reports.items()),
            'Incomplete Firefox WebGPU coverage')
    return hashes


def check_access(receipt, access, instance):
    require(access['instance'] == receipt['instance'] == instance and
            access['nodes'] == [receipt['card'], receipt['render']], 'Unadmitted graphics device')


def valid_names(names):
    return isinstance(names, list) and names and all(
        isinstance(name, str) and re.fullmatch('[A-Za-z0-9][A-Za-z0-9_.+-]*', name)
        for name in names) and len(set(names)) == len(names)


def check_desktop(receipt, access, instance, kernel):
    check_access(receipt, access, instance)
    require(receipt['kernel'] == kernel and type(receipt['uid']) is int and
            receipt['uid'] == access['uid'] > 0, 'Wrong desktop kernel or user')
    processes = receipt['processes']
    require(isinstance(processes, dict) and valid_names(list(processes)) and
            all(type(pid) is int and pid > 0 for pid in processes.values()) and
            len(set(processes.values())) == len(processes) and
            type(receipt['elapsed_ns']) is int and receipt['elapsed_ns'] >= 3000000000,
            'Invalid desktop observation')
    return sorted(processes)


FORMATS = (44, 37, 50, 43, 97)
MODIFIERS = {'opaque': '7f57535800000001', 'linear': '0000000000000000'}
GBM_FORMATS = ('XRGB8888', 'ARGB8888', 'XBGR8888', 'ABGR8888')


GBM_RGB30 = ('XRGB2101010', 'ARGB2101010', 'XBGR2101010', 'ABGR2101010')


def check_gbm(rows, modifier, mode, formats=GBM_FORMATS):
    formats = formats if mode != 'shared' else ()
    require(len(rows) == (len(formats) or 1), 'Incomplete GBM formats')
    for i, row in enumerate(rows):
        kind = f'{mode}={formats[i]}' if formats else mode
        reject = f' reject_linear={int(modifier != MODIFIERS["linear"])}' if formats else ''
        stride = re.fullmatch(rf'PASS GBM {kind} modifier=0x{modifier} stride=([1-9]\d{{0,9}}){reject}', row)
        require(stride and 257 * 4 <= int(stride[1]) <= 0x7fffffff, 'Invalid shared GBM image')


def check_layouts(lines, producer, linear):
    require(len(lines) == len(FORMATS) * len(MODIFIERS) + 2 and lines[0] == producer
            and lines[-1] == 'PASS DMA-BUF modifier queries for 5 formats',
            'Incomplete modifier queries or different producer')
    result = {layout: {} for layout in MODIFIERS}
    relay_fields = set()
    rows = iter(lines[1:-1])
    for fmt in FORMATS:
        for layout, modifier in MODIFIERS.items():
            match = re.fullmatch(rf'DMA-BUF caps format={fmt} modifier={modifier} planes=([0-4]) '
                                 r'import=([01]) export=([01]) dedicated=([01])(?: reexport=([01]))?', next(rows))
            require(match, 'Unexpected modifier query order or flags')
            planes, imp, exp, dedicated = map(int, match.groups()[:4])
            relay_fields.add(match[5] is not None)
            require(match[5] != '1' or (imp and exp), 'Re-export without import and export support')
            require(planes or not (imp or exp or dedicated), 'Capabilities on an unlisted modifier')
            if layout == 'opaque' or linear:
                require(planes == 1 and imp and exp, f'Unsupported {layout} DMA-BUF transfer for format {fmt}')
            result[layout][str(fmt)] = dict(planes=planes, importable=bool(imp), exportable=bool(exp),
                                            dedicated_only=bool(dedicated))
            if match[5] is not None:
                result[layout][str(fmt)]['reexport'] = match[5] == '1'
    require(len(relay_fields) == 1, 'Incomplete re-export capability report')
    return result


def check_probe_nodes(kms, instance, kernel):
    require(kms['instance'] == instance and kms['kernel'] == kernel and
            re.fullmatch(r'/dev/dri/card[0-9]+', kms['card']) and
            re.fullmatch(r'/dev/dri/renderD[0-9]+', kms['render']) and
            kms['nodes'] == ['226:' + kms['card'][len('/dev/dri/card'):],
                             '226:' + kms['render'][len('/dev/dri/renderD'):]] and
            int(kms['nodes'][0][4:]) < 64 and 128 <= int(kms['nodes'][1][4:]) < 192, 'Invalid probe identity')


WSI_PALETTE = ('ffe02040', 'ff20e060', 'ff2040e0', 'ffe0c020', 'ffe020c0', 'ff20c0e0',
               'ff303030', 'ff909090', 'ffe0e0e0')


def check_xcb_frames(lines, fmt):
    require(fmt in ('XRGB8888', 'XBGR8888', 'XRGB2101010', 'XBGR2101010') and len(lines) == 36,
            'Missing XCB visual or frames')
    bits = 10 if fmt.endswith('2101010') else 8
    palette = []
    for color in WSI_PALETTE:
        channels = bytes.fromhex(color)[1:]
        if fmt.startswith('XBGR'):
            channels = channels[::-1]
        pixel = 0
        for channel in channels:
            pixel = (pixel << bits) | ((channel * ((1 << bits) - 1) + 127) // 255)
        palette.append(f'{pixel:08x}')
    phases = {0: 3, 3: 0, 4: 15, 15: 4, 5: 31, 31: 5}
    for frame in range(32):
        phase = phases.get(frame, frame)
        stride = (1, 2, 4, 5)[phase // 9]
        pixels = ''.join(palette[(phase + stride * i) % 9] for i in range(9))
        require(lines[2 + frame + frame // 16] == f'WSI XCB frame={frame} pattern={phase} pixels={pixels}',
                f'Incorrect XCB readback at frame {frame}')
    require(lines[-1] == 'PASS Vulkan XCB WSI 32 presents, resize and 288 verified XCB samples',
            'Missing XCB readback completion')


def wsi_driver(line, gpu, backend):
    require(isinstance(gpu, str) and gpu.strip(), 'Missing native GPU name')
    prefix = f'WSI GPU=Virtio-GPU Venus ({gpu}) vendor=1af4 device=1050 driver='
    require(line.startswith(prefix) and line[len(prefix):].strip(), f'Unexpected {backend} GPU')
    return line[len(prefix):]


def check_wayland(receipt, instance, kernel, gpu, uid, processes=None):
    check_probe_nodes(receipt, instance, kernel)
    require(receipt['stage'] == 'wayland' and isinstance(receipt['probes'], list) and
            len(receipt['probes']) == 1, 'Expected one Wayland probe')
    probe = receipt['probes'][0]
    lines = probe['lines']
    require(probe['name'] == 'vulkan-wayland' and type(probe['status']) is int and probe['status'] == 0 and
            re.fullmatch('[0-9a-f]{64}', probe['sha256']) and isinstance(lines, list) and len(lines) == 37 and
            all(isinstance(line, str) and 'FAIL' not in line for line in lines),
            'Failed or incomplete Wayland probe')
    peer = re.fullmatch(r'Wayland peer pid=([1-9][0-9]*) uid=([1-9][0-9]*)', lines[0])
    require(peer and int(peer[2]) == uid and (processes is None or int(peer[1]) in processes.values()),
            'Unverified Wayland compositor')
    lines = lines[1:]
    driver = wsi_driver(lines[0], gpu, 'Wayland')
    unique = ' argb32=' in lines[2]
    readback = unique or ' argb=' in lines[2]
    patterns = set()
    for i, size in enumerate(('640x480', '512x384')):
        start = 1 + 17 * i
        require(re.fullmatch(rf'WSI swapchain={size} images=([1-9]|1[0-6]) recreated={i}', lines[start]),
                'Missing Wayland swapchain or resize')
        for j in range(16):
            frame = 16 * i + j
            expected = f'Wayland presented frame={frame}'
            if readback:
                stride = (1, 2, 4, 5)[frame // 9] if unique else 1
                expected += ' argb32=' if unique else ' argb='
                expected += ''.join(WSI_PALETTE[(frame + stride * k) % 9] for k in range(9))
                patterns.add(lines[start + 1 + j][-72:])
            require(lines[start + 1 + j] == expected, 'Incorrect Wayland frame or readback')
    require(lines[-1] == 'PASS Vulkan Wayland WSI 32 presentation confirmations and resize',
            'Missing Wayland completion')
    require(not unique or len(patterns) == 32, 'Repeated Wayland pattern')
    return dict(binary=probe['sha256'], driver=driver, presentations=32,
                samples=288 if readback else 0, distinct_patterns=len(patterns))


def check_probes(kms, x11, instance, kernel, require_linear=False, *, gpu):
    for field in ('instance', 'kernel', 'card', 'render', 'nodes'):
        require(kms[field] == x11[field], 'Different probe sessions or devices')
    check_probe_nodes(kms, instance, kernel)
    lines = {}
    hashes = {}
    names_kms = ['dumb', 'gbm-share', 'vulkan-dmabuf']
    implicit = any(p['name'] == 'gbm-share-implicit' for p in kms['probes'])
    if implicit:
        names_kms.insert(2, 'gbm-share-implicit')
    gbm_rgb30 = any(p['name'] == 'gbm-share-rgb30' for p in kms['probes'])
    if gbm_rgb30:
        names_kms.insert(-1, 'gbm-share-rgb30')
    implicit_rgb30 = any(p['name'] == 'gbm-share-implicit-rgb30' for p in kms['probes'])
    if implicit_rgb30:
        names_kms.insert(-1, 'gbm-share-implicit-rgb30')
    if any(p['name'] == 'vulkan-dmabuf-layouts' for p in kms['probes']):
        names_kms.insert(1, 'vulkan-dmabuf-layouts')
    linear = any(p['name'].endswith('-linear') for p in kms['probes'] if isinstance(p['name'], str))
    require(linear or not require_linear, 'Missing linear sharing suite')
    if linear:
        names_kms.extend(['gbm-share-linear', 'vulkan-dmabuf-linear'])
    direct = any(p['name'] == 'vulkan-dmabuf-direct' for p in kms['probes'])
    if direct:
        names_kms.append('vulkan-dmabuf-direct')
    names_kms.append('cpu-scanout')
    for stage, record, names in [('kms', kms, names_kms),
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
    dumb = ['PASS dumb/fb/prime ' + size for size in ['32x32', '257x129', '1920x1080']]
    lifetime = dumb + ['PASS GETFB GETFB2 RMFB CLOSEFB lifetime']
    legacy = [f'PASS legacy ADDFB bpp={bits} depth={depth} fourcc=[{fmt}] fb_only=1'
              for bits, depth, fmt in ((8, 8, 'C8  '), (16, 15, 'XR15'), (16, 16, 'RG16'),
                                       (24, 24, 'RG24'), (32, 24, 'XR24'), (32, 30, 'XR30'), (32, 32, 'AR24'))]
    dumb_legacy = lines['dumb'][len(lifetime):len(lifetime) + len(legacy)] == legacy
    if dumb_legacy:
        lifetime += legacy
    recovery = [f'PASS dumb PRIME bpp={bpp} after_exit=1 isolated=1 fb_only=1' for bpp in (8, 16, 24, 32)]
    wide_rows = ['PASS dumb views bpp=64 formats=4 offset=2 siblings=1',
                 'PASS dumb PRIME bpp=64 after_exit=1 isolated=1 fb_only=1']
    dumb_wide = lines['dumb'][-2:] == wide_rows
    dumb_rows = lines['dumb'][:-2] if dumb_wide else lines['dumb']
    extra_views = ['PASS dumb views bpp=24 formats=2 offset=2 siblings=1', recovery[2],
                   'PASS dumb views bpp=32 formats=8 offset=2 siblings=1', recovery[3]]
    dumb_rgbx = dumb_wide and dumb_rows[-4:] == extra_views
    if dumb_rgbx:
        dumb_rows = dumb_rows[:-4] + recovery[2:]
    dumb_rgb16 = dumb_rgbx and 'PASS dumb views bpp=16 formats=18 offset=2 siblings=1' in dumb_rows
    word_count = 18 if dumb_rgb16 else 10
    dumb_views = any(dumb_rows == lifetime + [
        f'PASS dumb views bpp=8 formats={n} offset=2 siblings=1', recovery[0],
        f'PASS dumb views bpp=16 formats={word_count} offset=2 siblings=1', *recovery[1:]] for n in ((3,) if dumb_wide else (2, 3)))
    require(not dumb_wide or dumb_views, 'Incomplete UNORM16 dumb framebuffer coverage')
    dumb_after_exit = dumb_views or lines['dumb'] == lifetime + recovery[1:]
    fb_lifetime = dumb_after_exit or lines['dumb'] == lifetime
    require(fb_lifetime or (not linear and lines['dumb'] == dumb), 'Incomplete DRM framebuffer coverage')
    dma = lines['vulkan-dmabuf']
    gate = 'PASS delayed Vulkan write, pending SYNC_FD before import'
    delayed = len(dma) == 13 and dma[2] == gate
    require(len(dma) == 12 + delayed and dma[0].startswith('Producer ') and len(dma[0]) > len('Producer ') and
            dma[1] == 'Consumer ' + dma[0][len('Producer '):], 'Vulkan device mismatch')
    capabilities = None
    if 'vulkan-dmabuf-layouts' in lines:
        require(hashes['vulkan-dmabuf-layouts'] == hashes['vulkan-dmabuf'], 'Different modifier query binary')
        capabilities = check_layouts(lines['vulkan-dmabuf-layouts'], dma[0], linear)
    expected = [(fmt, w, h) for fmt in FORMATS for w, h in ((257, 129), (1005, 1015))]
    layouts = {'': MODIFIERS['opaque']}
    if linear:
        layouts['-linear'] = MODIFIERS['linear']
    cpu = lines['cpu-scanout']
    channels = bool(cpu) and cpu[0].startswith('KMS channels ')
    # Older receipts lack the producer-exit check. Do not allow a mix of
    # old and new rows to qualify a subset of formats or layouts.
    gbm_names = [name for name in lines if name.startswith('gbm-share')]
    marker = ' after_exit=1'
    after_exit = all(row.endswith(marker) for name in gbm_names for row in lines[name])
    if after_exit:
        for name in gbm_names:
            lines[name] = [row.removesuffix(marker) for row in lines[name]]
    # Old receipts only rejected LINEAR after a native FB had already
    # published its descriptor. Require consistent ordering coverage
    # across every non-linear framebuffer variant in this session.
    replay_marker = ' fb_replay=1'
    frame_rows = [row for name in gbm_names for row in lines[name] if ' reject_linear=' in row]
    gbm_replay = bool(frame_rows) and all(row.endswith(replay_marker) for row in frame_rows)
    if gbm_replay:
        require(after_exit, 'Missing GBM producer exit for GETFB2 replay')
        for name in gbm_names:
            lines[name] = [row.removesuffix(replay_marker) if ' reject_linear=' in row else row
                           for row in lines[name]]
    first_marker = ' linear_first=1'
    opaque_rows = [row for name in gbm_names for row in lines[name] if ' reject_linear=1' in row]
    linear_first = bool(opaque_rows) and all(row.endswith(first_marker) for row in opaque_rows)
    if linear_first:
        require(after_exit, 'Missing GBM producer exit for linear-first checks')
        for name in gbm_names:
            lines[name] = [row.removesuffix(first_marker) if ' reject_linear=1' in row else row
                           for row in lines[name]]
    plane_marker = ' linear_plane=1 pitch_checked=1'
    plane_rows = lines.get('gbm-share-linear', [])
    linear_plane = bool(plane_rows) and all(row.endswith(plane_marker) for row in plane_rows)
    if linear_plane:
        require(channels and after_exit and linear_first, 'Missing paired GBM framebuffer checks')
        lines['gbm-share-linear'] = [row.removesuffix(plane_marker) for row in plane_rows]
    if gbm_replay:
        require(linear_first and (not plane_rows or not channels or linear_plane),
                'Incomplete GBM layout checks before GETFB2 replay')
    adapter = kms.get('gbm_adapter')
    if 'gbm_adapter' in kms:
        require((implicit or implicit_rgb30) and re.fullmatch('[0-9a-f]{64}', adapter), 'Unexpected GBM adapter')
    if implicit:
        require(hashes['gbm-share-implicit'] == hashes['gbm-share'], 'Different implicit GBM binary')
        check_gbm(lines['gbm-share-implicit'], MODIFIERS['opaque'], 'implicit')
    if gbm_rgb30:
        require(after_exit and hashes['gbm-share-rgb30'] == hashes['gbm-share'], 'Missing GBM RGB30 producer exit or different binary')
        check_gbm(lines['gbm-share-rgb30'], MODIFIERS['opaque'], 'framebuffer', GBM_RGB30)
    if implicit_rgb30:
        require(after_exit and hashes['gbm-share-implicit-rgb30'] == hashes['gbm-share'],
                'Missing implicit RGB30 producer exit or different binary')
        check_gbm(lines['gbm-share-implicit-rgb30'], MODIFIERS['opaque'], 'implicit', GBM_RGB30)
    vk_after_exit = all(row.endswith(marker) for suffix in layouts
                        for row in lines['vulkan-dmabuf' + suffix][2 + delayed:])
    late_readbacks = len(expected) * len(layouts) if vk_after_exit else 0
    late_bytes = sum(w * h * (8 if fmt == 97 else 4) for fmt, w, h in expected) * len(layouts) if vk_after_exit else 0
    sync_fds = 0
    ipc_apis = set()
    ipc_fds = 0
    reexports = {}
    dropped_imports = set()
    for suffix, modifier in layouts.items():
        for name in ('gbm-share', 'vulkan-dmabuf'):
            require(hashes[name + suffix] == hashes[name], 'Different binaries across layouts')
        check_gbm(lines['gbm-share' + suffix], modifier, 'framebuffer' if channels else 'shared')
        rows = lines['vulkan-dmabuf' + suffix]
        require(len(rows) == 12 + delayed and rows[:2] == dma[:2], 'Vulkan sharing device mismatch')
        require(not delayed or rows[2] == gate, 'Missing delayed Vulkan write')
        for row, (fmt, w, h) in zip(rows[2 + delayed:], expected):
            if vk_after_exit:
                row = row.removesuffix(marker)
            packed = w * (8 if fmt == 97 else 4)
            match = re.fullmatch(rf'PASS DMA-BUF format={fmt} {w}x{h} modifier={modifier} '
                                 rf'pitch=([1-9]\d{{0,19}}) sync=(fd|signalled) bytes={packed * h} after_producer_free=1'
                                 r'(?: ipc_submit=([12]) ipc_sync=(fd|signalled)(?: ipc_reexport=([01])'
                                 r'(?: dropped_import=([12]))?)?)?', row)
            require(match and packed <= int(match[1]) <= (2**64 - 1 - packed) // (h - 1),
                    'Incomplete external image readback')
            sync_fds += match[2] == 'fd'
            ipc_apis.add(match[3])
            ipc_fds += match[4] == 'fd'
            dropped_imports.add(match[6])
            require(match[6] is None or match[6] == ('1' if w == 257 else '2'),
                    'Incorrect Vulkan import release order')
            key = f'{modifier}/{fmt}'
            if capabilities:
                caps = capabilities['linear' if suffix else 'opaque'][str(fmt)]
                reported = None if match[5] is None else match[5] == '1'
                require(caps.get('reexport') is reported, 'Re-export result differs from modifier query')
            require(reexports.setdefault(key, match[5]) == match[5],
                    'Inconsistent DMA-BUF re-export across image sizes')
    require(dropped_imports in ({None}, {'1', '2'}), 'Incomplete repeated Vulkan import evidence')
    require(all(value is None for value in reexports.values()) or
            all(value is not None for value in reexports.values()), 'Incomplete DMA-BUF re-export evidence')
    require(len(ipc_apis) == 1 and (vk_after_exit or ipc_apis == {None}),
            'Inconsistent submission evidence after producer exit')
    ipc_api = ipc_apis.pop()
    rgb30 = bool(cpu) and cpu[0].startswith('KMS rgb30 ')
    unorm16 = bool(cpu) and cpu[0].startswith('KMS unorm16 ')
    word = next((name for name in ('rgb4444', 'rgb5551') if cpu and cpu[0].startswith(f'KMS {name} ')), None)
    patterns = 4 if rgb30 or unorm16 or word else 3
    chains = len(cpu) == patterns + 3 and re.fullmatch(
        r'PASS DMA-BUF 4 fence chains, pending=([0-4]), 8 ordered flips', cpu[-2])
    atomic = (len(cpu) == patterns + 2 or bool(chains)) and cpu[patterns] == (
        'PASS atomic disable/enable, TEST_ONLY valid/invalid, 8 nonblocking flips, 8 OUT_FENCE, 7 IN_FENCE')
    require((len(cpu) == patterns + 1 or atomic) and cpu[-1] ==
            'PASS CPU modeset, 2 DIRTYFB, 32 page flips with exclusive FLUSH acknowledgements',
            'Incomplete CPU scanout')
    packed = cpu[0].startswith('KMS packed ')
    last_frame = 50 if chains else 42 if atomic else 34
    handoff = cpu[0].startswith('KMS handoff ')
    indexed = cpu[0].startswith('KMS indexed ')
    if indexed:
        require(chains and dumb_views and 'PASS dumb views bpp=8 formats=3 offset=2 siblings=1' in lines['dumb'],
                'Missing C8 framebuffer or atomic coverage')
        labels = ['indexed pattern=0 format=C8 atomic=1 invalid_rejected=1',
                  'indexed pattern=1 format=C8 legacy=1 readback=1',
                  'indexed pattern=2 format=C8 dirty=1 flip=1']
    elif handoff:
        require(chains, 'Missing atomic coverage for framebuffer handoff')
        labels = ['handoff pattern=0 closed_active=1 after_exit=1',
                  'handoff pattern=1 recovered=1 dirty=1',
                  'handoff pattern=2 flipped=1 retired=1 active_rmfb=1']
    elif word:
        require(chains and dumb_rgb16, 'Missing RGB16 PRIME or atomic coverage')
        labels = [f'{word} pattern={i} format={order}{word[3:]} offset=1'
                  for i, order in zip((0, 1, 2, 6), ('RGBX', 'BGRX', 'RGBA', 'BGRA'))]
    elif unorm16:
        require(chains and dumb_wide, 'Missing UNORM16 PRIME or atomic coverage')
        labels = [f'unorm16 pattern={i} format={fmt} offset=1'
                  for i, fmt in zip((0, 1, 2, 6), ('XRGB16161616', 'XBGR16161616', 'ABGR16161616', 'ARGB16161616'))]
    elif rgb30:
        require(chains, 'Missing atomic coverage for depth 30')
        labels = [f'rgb30 pattern={i} format={fmt} offset={int(i != 0)}'
                  for i, fmt in zip((0, 1, 2, 6), ('XRGB2101010', 'XBGR2101010', 'ABGR2101010', 'ARGB2101010'))]
    elif channels:
        require(chains, 'Missing atomic coverage for RGB channels')
        labels = [f'channels pattern={i} format={fmt} offset=1'
                  for i, fmt in enumerate(('XBGR8888', 'ABGR8888', 'BGR888'))]
    elif packed:
        labels = [f'packed pattern={i} depth={depth} bpp={bpp}'
                  for i, (depth, bpp) in enumerate(((15, 16), (16, 16), (24, 24)))]
    else:
        labels = [f'pattern={i} frame={frame}' for i, frame in enumerate((0, 2, last_frame))]
    fenced = cpu[1].startswith('KMS nonblock ')
    if fenced:
        require(chains and not (packed or channels or rgb30 or unorm16 or word or handoff or indexed), 'Invalid nonblocking submission sequence')
        labels[1:] = [f'nonblock pattern={i} input={kind} pending=1 late_write=1'
                      for i, kind in enumerate(('explicit', 'implicit'), 1)]
    pan = cpu[0].startswith('KMS pan ')
    damage = pan and cpu[1].startswith('KMS pan ')
    if pan:
        viewport = re.fullmatch(r'KMS pan pattern=0 origin=([1-9]\d{0,3}),([1-9]\d{0,3}) size=([1-9]\d{0,3})x([1-9]\d{0,3})', cpu[0])
        require(viewport and chains and not fenced, 'Invalid panning observation')
        x, y, w, h = map(int, viewport.groups())
        require(x == w // 4 and y == h // 4 and x + w <= 8192 and y + h <= 8192,
                'Invalid viewport origin or extent')
        labels[0] = f'pan pattern=0 origin={x},{y}'
        if damage:
            require(w >= 16 and h >= 16, 'Viewport too small for damage clips')
            labels[1:] = ['pan pattern=1 clips=9', 'pan pattern=2 clips=0']
    sizes = [re.fullmatch(rf'KMS {label} size=([1-9]\d*x[1-9]\d*)', cpu[i])
             for i, label in enumerate(labels)]
    require(all(sizes) and len({m[1] for m in sizes}) == 1, 'Invalid KMS pattern sequence')
    queue_family = None
    direct_sync2 = direct_imported = False
    multi_queue = gpu30 = fb_only = recreated = direct_exit = late_import = release_orders = False
    if direct:
        require(chains and not (channels or packed or pan or fenced or rgb30 or unorm16 or word or handoff or indexed), 'Mixed direct and CPU pattern suites')
        require(hashes['vulkan-dmabuf-direct'] == hashes['vulkan-dmabuf'], 'Different direct scanout binary')
        # Direct scanout is another invocation of the same executable. Keep
        # its suite flag, but count the binary only once across KMS suites.
        del hashes['vulkan-dmabuf-direct']
        records = lines['vulkan-dmabuf-direct']
        has_queue = any(row.startswith('KMS release ') for row in records)
        gpu30 = len(records) == (10 if has_queue else 6)
        fb_only = any(' fb_only=1 ' in row for row in lines['vulkan-dmabuf-direct'])
        direct_imported = any(' live_import=1 ' in row for row in records)
        lifetime = 'live_import=1 ' if direct_imported else 'fb_only=1 ' if fb_only else ''
        recreated = any(' prime_recreate=1 ' in row for row in lines['vulkan-dmabuf-direct'])
        if recreated:
            require(fb_only or direct_imported, 'Missing framebuffer lifetime')
            lifetime += 'prime_recreate=1 '
        direct_exit = any(' after_exit=1 ' in row for row in lines['vulkan-dmabuf-direct'])
        if direct_exit:
            require(recreated, 'Direct producer exit requires framebuffer reconstruction')
            lifetime += 'after_exit=1 '
        release_orders = any(' first_free=' in row for row in lines['vulkan-dmabuf-direct'])
        late_import = any(' late_import=1 ' in row for row in lines['vulkan-dmabuf-direct'])
        if late_import:
            require(direct_exit and release_orders, 'Late import requires producer exit and both release orders')
            lifetime += 'late_import=1 '
        require(not release_orders or recreated, 'Release orders require framebuffer reconstruction')
        if direct_imported:
            require(has_queue and recreated and not (fb_only or direct_exit or release_orders),
                    'Imported presentation requires both live devices')
        def release(i):
            if direct_imported:
                return f'dropped_import={1 + i % 2} '
            if not release_orders:
                return ''
            return 'first_free=image ' if i < 2 else 'first_free=memory '
        formats = (('XRGB2101010', 'XBGR2101010', 'ABGR2101010', 'ARGB2101010') if gpu30
                   else ('XRGB8888', 'XBGR8888', 'ABGR8888'))
        frames = [f'KMS direct pattern={i} format={fmt} layout={"explicit" if i < 2 else "implicit"} '
                  f'cpu_uploads=0 {lifetime}{release(i)}size={sizes[0][1]}' for i, fmt in enumerate(formats)]
        if has_queue:
            require(recreated and (direct_imported or release_orders) and len(records) >= 2, 'Incomplete queue replay')
            first = re.fullmatch(r'KMS release phase=0 queues=([12]) family=(0|[1-9]\d?) index=[01](?: submit=1)?', records[1])
            require(first and int(first[2]) < 64, 'Invalid direct queue family')
            count, queue_family = map(int, first.groups())
            multi_queue = count == 2
            tagged = records[1].endswith(' submit=1')
            direct_sync2 = tagged and any(row.endswith(' submit=2') for row in records)
            def submission(i):
                if not tagged:
                    return ''
                return ' submit=2' if direct_sync2 and i in (1, 2) else ' submit=1'
            frames = [line for i, frame in enumerate(frames) for line in
                      (f'KMS release phase={i} queues={count} family={queue_family} '
                       f'index={1 - i % 2 if multi_queue else 0}{submission(i)}', frame)]
        require(records == [dma[0], *frames, 'PASS direct Vulkan KMS scanout'],
                'Incomplete direct Vulkan scanout')
    dri = lines['dri3']
    require(len(dri) in (2, 3) and dri[0] in [f'DRI3 opened={node} expected render={kms["nodes"][1]}'
                                             for node in kms['nodes']], 'Missing DRI3 exchange')
    exchange = re.fullmatch(r'PASS DRI3 1\.([1-9]\d{0,8}) pixmap write/read and GBM reimport '
                            r'modifier=7f57535800000001 stride=([1-9]\d{0,9})', dri[-1])
    require(exchange and int(exchange[1]) >= 2 and 257 * 4 <= int(exchange[2]) <= 0x7fffffff,
            'Invalid DRI3 version, modifier or stride')
    dri3_replay = len(dri) == 3
    wsi = lines['vulkan-xcb']
    x11_format = None
    if dri3_replay:
        replay = re.fullmatch(r'DRI3 clients=2 size=257x129 producer_closed=1 retained=33153 rewritten=33153 '
                              r'format=(X(?:RGB|BGR)(?:8888|2101010))', dri[1])
        require(replay, 'Incomplete DRI3 second-client readback')
        x11_format = replay[1]
        require(len(wsi) in (8, 37) and wsi[1] == f'WSI XCB format={x11_format}', 'DRI3 and Vulkan XCB visual mismatch')
        wsi = [wsi[0], *wsi[2:]]
    require(wsi, 'Missing XCB device')
    driver = wsi_driver(wsi[0], gpu, 'XCB')
    require(dma[0] == f'Producer Virtio-GPU Venus ({gpu}) {driver}', 'Unexpected XCB device')
    xcb_frames = len(wsi) == 36
    if xcb_frames:
        check_xcb_frames(wsi, x11_format)
    else:
        require(len(wsi) == 7 and
                [wsi[i] for i in (2, 3, 5)] == [f'WSI pattern={phase} XCB samples=9' for phase in (3, 4, 5)] and
                wsi[-1] == 'PASS Vulkan XCB WSI 32 presents, resize and 27 verified XCB samples',
                'Incomplete WSI coverage')
    swaps = [re.fullmatch(rf'WSI swapchain=([1-9]\d*x[1-9]\d*) images=([1-9]|1[0-6]) recreated={i}', wsi[j])
             for i, j in enumerate((1, 18 if xcb_frames else 4))]
    require(all(swaps) and swaps[0][1] != swaps[1][1], 'Missing WSI resize')
    return dict(binaries=hashes, dri3_replay=dri3_replay, x11_format=x11_format,
                xcb_frames=xcb_frames, xcb_samples=288 if xcb_frames else 27,
                x11_rgb24=x11_format in ('XRGB8888', 'XBGR8888'),
                x11_rgb30=x11_format in ('XRGB2101010', 'XBGR2101010'), fb_lifetime=fb_lifetime, dumb_after_exit=dumb_after_exit,
                dumb_legacy=dumb_legacy, dumb_views=dumb_views, dumb_wide=dumb_wide, dumb_rgbx=dumb_rgbx, dumb_rgb16=dumb_rgb16,
                image_readbacks=len(expected) * len(layouts), sync_fds=sync_fds, linear=linear,
                layout_capabilities=capabilities, firefox=check_firefox(x11['firefox']) if 'firefox' in x11 else None,
                packed=packed, direct=direct and not gpu30, direct_rgb30=gpu30, direct_fb_only=fb_only, direct_recreate=recreated,
                direct_sync2=direct_sync2,
                direct_imported=direct_imported, direct_live=direct and not (direct_exit or direct_imported), direct_after_exit=direct_exit, direct_multi_queue=multi_queue, direct_queue_family=queue_family, direct_late_import=late_import,
                direct_early_import=direct_exit and not late_import, direct_release_orders=release_orders, channels=channels, pan=pan, damage=damage, handoff=handoff, indexed=indexed, fenced=fenced, rgb30=rgb30, unorm16=unorm16,
                rgb4444=word == 'rgb4444', rgb5551=word == 'rgb5551',
                gbm_formats=list(GBM_FORMATS) if channels else [], gbm_implicit=implicit, gbm_rgb30=gbm_rgb30,
                gbm_implicit_rgb30=implicit_rgb30, gbm_adapter=adapter,
                gbm_after_exit=after_exit, gbm_fb_replay=gbm_replay, gbm_linear_first=linear_first,
                gbm_linear_plane=linear_plane, vulkan_after_exit=vk_after_exit,
                after_exit_readbacks=late_readbacks, after_exit_bytes=late_bytes,
                ipc_sync2=ipc_api == '2', ipc_sync_fds=ipc_fds if ipc_api else None,
                repeated_imports=dropped_imports == {'1', '2'},
                ipc_reexport=bool(reexports) and all(value == '1' for value in reexports.values()),
                ipc_reexport_formats=sorted(key for key, value in reexports.items() if value == '1'),
                atomic=atomic, delayed=delayed, delayed_readbacks=len(layouts) if delayed else 0,
                pending_chains=int(chains[1]) if chains else None,
                driver=dma[0][len('Producer '):], swapchains=[m[1] for m in swaps])


def check_display_retries(directory, required=False):
    stderr = directory / 'native.stderr'
    require(not stderr.is_symlink(), 'Invalid native stderr')
    if required or stderr.exists():
        require(stderr.is_file(), 'Invalid native stderr')
        with stderr.open('rb') as stream:
            for line in stream:
                require(b'WSX_SCANOUT_RETRY:' not in line or b'exhausted' not in line,
                        'Scanout retry limit exhausted')
        return True
    return False


def check_runtime(directory, native, instance):
    path = directory / 'component-source.json'
    if not path.exists() and not path.is_symlink():
        return None
    source = read(path)
    require(isinstance(source, dict), 'Invalid runtime receipt')
    if 'verified_manifest' not in source and 'instance' not in source:
        return None
    root = PureWindowsPath(source['directory'])
    require(source['instance'] == instance and root.is_absolute()
            and root / 'wsx-native-host.exe' == PureWindowsPath(native['executable']),
            'Runtime receipt belongs to another session or executable')
    raw = source['verified_manifest']
    require(isinstance(raw, str), 'Invalid runtime manifest')
    manifest = json.loads(raw)
    require(isinstance(manifest, dict) and manifest['kind'] == 'wsx-native-runtime'
            and manifest['schema_version'] == 1 and manifest['mode'] == source['mode'] == 'zero-copy',
            'Unexpected SectionFS runtime')
    for name in ('wsx-native-host.exe', 'libvirglrenderer-1.dll'):
        item = manifest['files'][name]
        require(type(item['bytes']) is int and item['bytes'] > 0
                and re.fullmatch('[a-f0-9]{64}', item['sha256']), 'Invalid runtime component')
    return hashlib.sha256(raw.encode('utf-8')).hexdigest()


def check_tokens(report, native, session, distro):
    require(report['instance'] == native['instance'] == session['instance'] and
            session['registration'] == distro, 'Token session mismatch')
    validate_observers({'check-graphics-tokens.ps1': report['observer_sha256']},
                       ['check-graphics-tokens.ps1'])
    processes = set()
    for role in ('caller', 'native', 'session'):
        token = report[role]
        pid = token['pid']
        created = token['creation_filetime']
        require(type(pid) is int and pid > 0 and pid not in processes and
                re.fullmatch(r'[1-9][0-9]{0,19}', created), 'Invalid token process')
        processes.add(pid)
        if role != 'caller':
            expected = native if role == 'native' else session
            require(pid == expected['pid'] and created == expected['creation_filetime'],
                    'Token process mismatch')
        require(token['same_user'] is True and token['standard'] is True and
                type(token['elevation_type']) is int and token['elevation_type'] == 1 and
                token['integrity'] == 'S-1-16-8192' and token['elevated'] is False and
                token['administrators'] is False and token['hyperv_administrators'] is False,
                f'Nonstandard Windows token for {role}')
    return report['observer_sha256']


def vulkan_identity(vk):
    identity = {}
    for key in ('device_uuid', 'driver_uuid'):
        value = vk[key]
        require(isinstance(value, list) and len(value) == 16 and
                all(type(b) is int and 0 <= b <= 255 for b in value) and any(value),
                f'Invalid Vulkan {key}')
        identity[key] = bytes(value).hex()
    mask = vk['node_mask']
    require(type(mask) is int and 0 < mask <= 0xffffffff, 'Invalid Vulkan node mask')
    return dict(identity, node_mask=mask)


def matched_adapter(report):
    require(type(report['schema_version']) is int and report['schema_version'] == 1
            and report['stage'] == 'windows_adapter_identity' and report['status'] == 'matched',
            'No matched Windows display adapter')
    selected = report['selected_adapter']
    require(isinstance(selected['display_path'], str) and selected['display_path'].strip(),
            'Missing active display path')
    vk = selected['vulkan']
    require(all(type(vk[k]) is int and 0 <= vk[k] <= 65535 for k in ('vendor_id', 'device_id')),
            'Invalid Vulkan PCI identity')
    return selected


def adapter_identity(selected, runtime):
    require(selected['display_path'] == runtime['adapter_device_path'], 'Graphics adapter mismatch')
    identity = vulkan_identity(selected['vulkan'])
    actual = vulkan_identity(runtime)
    require(identity['node_mask'] == actual['node_mask'], 'Graphics node mismatch')
    require(identity == actual, 'Graphics adapter mismatch')
    return identity


def check_loaded_modules(records, directory, group):
    """Bind all Guest observers to one verified SectionFS group."""
    if not any('loaded_module_notes' in record for record, _ in records):
        return False
    guest = Path(__file__).resolve().parents[1] / 'core/guest'
    verify = runpy.run_path(str(guest / 'module-group.py'))['verify']
    actual = verify(directory / 'module-group', group, guest / 'module-reuse.py')
    require(actual['owner_configuration_abi'] == 3, 'Expected SectionFS module group')
    expected = {name: item['build_note'] for name, item in actual['files'].items()}
    for record, _ in records:
        require(record.get('loaded_module_notes') == expected,
                'Guest loaded modules differ from the verified group or observation is incomplete')
    return True


def inspect(directory, patterns=False, probes=False, require_linear=False):
    def record(name):
        return read(directory / (name + '.json'))

    native = record('native')
    instance = str(uuid.UUID(native['instance']))
    require(uuid.UUID(instance).int, 'Empty session identity')
    state = record('state')
    require(isinstance(state, dict), "Invalid desktop state")
    runtime = record('wsx-runtime')
    require(isinstance(runtime, dict), "Invalid runtime profile")
    log = directory / f'wsx-native-{{{instance}}}.log'
    require(not log.is_symlink() and log.is_file(), 'Missing native log')
    lines = log.read_text(encoding='utf-8').splitlines()
    starts = [line for line in lines if line.startswith('WSX_NATIVE: SectionFS protocol-v2 session=')]
    require(len(starts) == 1 and starts[0].partition('session=')[2].partition(' ')[0] == '{' + instance + '}',
            'Native log identity mismatch')
    if state.get('phase') != 'first_frame_observed':
        reason = 'No first frame'
        for line in lines:
            failure = re.fullmatch(r'WSX_INPUT: Input Hyper-V (bind|listen) port=([0-9]{1,10}) error=([0-9]{1,10})', line)
            port = runtime.get('port')
            if type(port) is int and 0 < port < 0xfffffffe:
                if line == 'WSX_INPUT: Input Hyper-V bind/listen':
                    reason += f'; input bind/listen failed on port {port + 1}'
                    break
                if failure and int(failure[2]) == port + 1:
                    reason += f'; input {failure[1]} failed on port {port + 1} (Winsock {failure[3]})'
                    break
        if any(line.startswith('WSX_NATIVE: SectionFS retirement unconfirmed') for line in lines):
            reason += '; SectionFS retirement unconfirmed'
        raise ValueError(reason)
    adapter = record('guest-adapter')
    launcher = adapter.get('launcher_sha256')
    require(launcher is None or isinstance(launcher, str) and re.fullmatch('[a-f0-9]{64}', launcher),
            'Invalid launcher digest')
    prepared = record('prepared')
    detail = state['detail']
    require(isinstance(detail, dict) and detail.get('phase') == 'first_frame_observed', 'No first frame')
    require(prepared['prepared'] is True and prepared['instance'] == adapter['instance'] == instance
            and detail['native']['instance'] == native['instance']
            and detail['native']['creation_filetime'] == native['creation_filetime']
            and detail['native']['pid'] == native['pid'], 'Session identity mismatch')
    distro = runtime['distribution']
    require(distro == record('registration')['name'] == detail['registration'], 'Registration mismatch')
    selected = matched_adapter(record('graphics-adapter-diagnostics'))
    vk = selected['vulkan']
    # Runtime PCI IDs identify the virtio GPU exposed to the Guest.
    require((runtime['vendor_id'], runtime['device_id']) == (0x1af4, 0x1050),
            'Unexpected virtual graphics device')
    identity = adapter_identity(selected, runtime)
    preflight = record('preflight')
    components = preflight['manifests']['components_verified']
    require(isinstance(components, dict), 'Invalid Guest component report')
    kernel = preflight['kernel']
    require(detail['kernel_crc_verified'] is True and kernel['symbol_crc_compatibility_admitted'] is True,
            'Kernel checks failed')
    group_path = directory / 'module-group' / 'module-group.json'
    require(not group_path.parent.is_symlink() and not group_path.is_symlink() and group_path.is_file(),
            'Missing or indirect module group')
    group_bytes = group_path.read_bytes()
    group = hashlib.sha256(group_bytes).hexdigest()
    require(group == runtime['sectionfs']['module_sha256'], 'Session module group mismatch')
    files = json.loads(group_bytes)['files']
    require(files.keys() == kernel['modules'].keys() == {
                'virtio-gpu.ko', 'drm_kms_helper.ko', 'virtio_msg.ko',
                'virtio_dma_buf.ko', 'wsx_sectionfs.ko'},
            'Module group differs from preflight')
    for name, item in files.items():
        path = directory / 'module-group' / name
        checked = kernel['modules'][name]
        require(not path.is_symlink() and path.is_file() and path.stat().st_size == item['bytes']
                and hashlib.sha256(path.read_bytes()).hexdigest() == item['sha256'] == checked['sha256']
                and checked['mismatches'] == [] and checked['unobserved'] == [], 'Unverified module')
    summary = check_retirement(lines, instance)
    input_attached = check_input_attachment(lines, instance, native['pid'], runtime.get('port'))
    display_log_checked = check_display_retries(directory, required=require_linear)
    presenters = check_presentation(lines)
    if patterns or probes:
        require(len(set(presenters)) >= 2, 'No confirmed switch between CPU and compositor contexts')
    monitor = detail['display']['guest']['monitor']
    require(detail['display']['display_fitted'] is True and monitor['width'] > 0 and monitor['height'] > 0,
            'No fitted display')
    observers = []
    desktop, feedback_record = {}, {}
    desktop_processes = None
    processes = None
    witness = directory / 'desktop-processes.json'
    if witness.exists() or witness.is_symlink():
        desktop = read(witness)
        observers.append((desktop, True))
        desktop_processes = check_desktop(desktop, prepared['access'], instance, kernel['kernel'])
        processes = desktop['processes']
    wayland = None
    feedback = directory / 'gpu-wayland.json'
    if feedback.exists() or feedback.is_symlink():
        feedback_record = read(feedback)
        observers.append((feedback_record, False))
        check_access(feedback_record, prepared['access'], instance)
        wayland = check_wayland(feedback_record, instance, kernel['kernel'], vk['name'], prepared['access']['uid'], processes)
    suite = None
    if probes:
        kms = record('gpu-kms')
        check_access(kms, prepared['access'], instance)
        x11 = record('gpu-x11')
        observers.extend([(kms, False), (x11, False)])
        suite = check_probes(kms, x11, instance, kernel['kernel'], require_linear, gpu=vk['name'])
        if suite['direct_after_exit']:
            suite['direct_native_replay'] = check_retired_frames(
                lines, suite['direct_rgb30'], suite['direct_late_import'])
        if suite['direct_queue_family'] is not None:
            suite['direct_queue_replay'] = check_release_queues(lines, suite)
            suite['direct_import_verified'] = suite['direct_imported'] and suite['direct_queue_replay']
            suite['direct_native_queue'] = suite['direct_multi_queue'] and suite['direct_queue_replay']
    hashes = observer_hashes(observers)
    loaded = check_loaded_modules(observers, directory, group)
    hashes.update(wayland_session_hash(desktop, feedback_record))
    tokens = directory / 'graphics-tokens.json'
    if tokens.exists() or tokens.is_symlink():
        hashes['check-graphics-tokens.ps1'] = check_tokens(read(tokens), native, record('session-pid'), distro)
    interactive = False
    if patterns or probes:
        deep = bool(suite and (suite['rgb30'] or suite['direct_rgb30']))
        window = record('window-patterns')
        # An inline observer can identify the source script without executing
        # that exact file. Keep the samples for diagnostics only.
        interactive = ('diagnostic_interactive' in window or 'interactive_command_sha256' in window)
        word = next((name for name in ('rgb4444', 'rgb5551') if suite and suite[name]), None)
        digest = check_patterns(window, native, deep, lines, unorm16=bool(suite and suite['unorm16']), word=word)
        if digest:
            hashes['check-window-patterns.ps1'] = digest
            if suite:
                suite['clean_patterns'] = not window['mismatches'] and window['unavailable'] == 0
                suite['window_samples'] = len(window['samples'])
    return dict(launcher_sha256=launcher, desktop_processes=desktop_processes, observer_sha256=hashes, input_attached=input_attached,
                instance=instance, distro=distro, desktop=adapter['implementation'],
                runtime=check_runtime(directory, native, instance),
                gpu=vk['name'], vendor=vk['vendor_id'], device=vk['device_id'],
                **identity, components=components,
                kernel=kernel['kernel'], module=files['virtio-gpu.ko']['sha256'], module_group=group,
                loaded_modules_verified=loaded, diagnostic_interactive=interactive,
                guest=adapter['sha256'], width=monitor['width'], height=monitor['height'],
                resources=summary['retired'], presenters=presenters, patterns_checked=patterns or probes,
                display_log_checked=display_log_checked, wayland=wayland, probes=suite)


def check_retirement(lines, instance):
    final = f'WSX_NATIVE: SectionFS retired instance={instance} guest=closed gpu=drained broker=closed'
    receipts = [i for i, line in enumerate(lines) if line.startswith('{"created":')]
    for line in lines:
        if line.startswith(('SectionFS drain ', 'WSX_NATIVE: entry failed',
                            'WSX_NATIVE: SectionFS retirement unconfirmed')):
            phase = re.match(r'SectionFS drain phase=([a-z-]{1,48})(?: |$)', line)
            raise ValueError('Failed drain' + (' at ' + phase[1] if phase else ''))
    require(len(receipts) == 1 and lines.count(final) == 1 and receipts[0] < lines.index(final),
            'Missing or ambiguous resource retirement')
    receipt = json.loads(lines[receipts[0]])
    require(receipt['released'] is True and type(receipt['created']) is int
            and type(receipt['retired']) is int and receipt['created'] == receipt['retired'] > 0,
            'Outstanding graphics resources')
    return receipt


KMS_BINARIES = ('cpu-scanout', 'dri3', 'dumb', 'gbm-share', 'vulkan-dmabuf', 'vulkan-xcb')
KMS_FIELDS = {'kms_suites', 'required_layouts', 'required_probes'}


def probe_names(case):
    names = list(KMS_BINARIES) if KMS_FIELDS & case.keys() else []
    if case.get('wayland'):
        names.append('vulkan-wayland')
    return names


def observer_names(case):
    names = ['run-probes.py'] if probe_names(case) or case.get('desktop_processes') else []
    if case.get('desktop_processes'):
        names.append('desktop-processes.py')
    if case.get('wayland_session'):
        names.append('wayland-session.py')
    if KMS_FIELDS & case.keys():
        names.append('check-window-patterns.ps1')
    if case.get('standard_tokens'):
        names.append('check-graphics-tokens.ps1')
    return names


def validate_observers(pins, names):
    require(names and isinstance(pins, dict) and set(pins) == set(names)
            and all(isinstance(h, str) and re.fullmatch('[a-f0-9]{64}', h) for h in pins.values()),
            'Invalid observer script pins')


def wayland_session_hash(desktop, feedback):
    key = 'wayland_session_sha256'
    if key not in desktop and key not in feedback:
        return {}
    digest = desktop.get(key)
    require(isinstance(digest, str) and re.fullmatch('[a-f0-9]{64}', digest)
            and digest == feedback.get(key), 'Missing or inconsistent Wayland session observer')
    return {'wayland-session.py': digest}


def observer_hashes(records):
    if not any('observer_sha256' in record for record, _ in records):
        return {}
    result = {}
    for record, desktop in records:
        pins = record.get('observer_sha256')
        names = ['run-probes.py', 'desktop-processes.py'] if desktop else ['run-probes.py']
        validate_observers(pins, names)
        for name, digest in pins.items():
            require(result.setdefault(name, digest) == digest, 'Observer changed during session')
    return result


KMS_VARIANTS = ('channels', 'direct', 'direct-rgb30', 'fenced', 'handoff', 'indexed', 'packed', 'pan', 'rgb30', 'rgb4444', 'rgb5551', 'unorm16')
PROBE_REQUIREMENTS = {
    'vulkan-repeated-imports': 'repeated_imports',
    'vulkan-ipc-reexport': 'ipc_reexport',
    'vulkan-ipc-sync2': 'ipc_sync2',
    'xcb-frames': 'xcb_frames',
    'clean-patterns': 'clean_patterns',
    'dumb-legacy': 'dumb_legacy', 'dumb-after-exit': 'dumb_after_exit', 'dumb-views': 'dumb_views', 'dumb-wide': 'dumb_wide', 'dumb-rgbx': 'dumb_rgbx', 'dumb-rgb16': 'dumb_rgb16',
    'dri3-replay': 'dri3_replay', 'x11-rgb24': 'x11_rgb24', 'x11-rgb30': 'x11_rgb30',
    'atomic': 'atomic', 'damage': 'damage', 'direct-fb-only': 'direct_fb_only', 'direct-recreate': 'direct_recreate',
    'direct-native-replay': 'direct_native_replay', 'direct-multi-queue': 'direct_native_queue', 'direct-live': 'direct_live',
    'direct-queue-replay': 'direct_queue_replay',
    'direct-sync2': 'direct_sync2', 'direct-imported': 'direct_import_verified',
    'direct-late-import': 'direct_late_import', 'direct-early-import': 'direct_early_import',
    'direct-after-exit': 'direct_after_exit', 'direct-release-orders': 'direct_release_orders', 'delayed': 'delayed', 'firefox': 'firefox',
    'gbm-fb-replay': 'gbm_fb_replay',
    'gbm-linear-first': 'gbm_linear_first', 'gbm-linear-plane': 'gbm_linear_plane',
    'vulkan-after-exit': 'vulkan_after_exit', 'gbm-after-exit': 'gbm_after_exit',
    'gbm-implicit': 'gbm_implicit', 'gbm-implicit-rgb30': 'gbm_implicit_rgb30',
    'gbm-rgb30': 'gbm_rgb30', 'layouts': 'layout_capabilities', 'pending': 'pending_chains',
}


def session_progress(repetitions, suites, count):
    """Select one compatible stack, then one execution path per suite."""
    def best_path(paths):
        return min((sorted(ids)[:count] for ids in paths), key=lambda ids: (-len(ids), ids), default=[])

    def select(group):
        if suites:
            return {suite: best_path(group.get(suite, {}).values()) for suite in suites}
        return {'session': best_path(ids for paths in group.values() for ids in paths.values())}

    def rank(selection):
        return (-sum(map(len, selection.values())), list(selection.values()))

    selected = min(map(select, repetitions.values()), key=rank, default=select({}))
    return {name: dict(instances=ids, remaining=count - len(ids)) for name, ids in selected.items()}


def coverage(rows, required, progress=None):
    require(len({r['instance'] for r in rows}) == len(rows), 'Duplicate session')
    missing = []
    base = {'distro', 'desktop', 'vendor', 'device', 'kernel', 'module', 'module_group', 'guest', 'runtime'}
    seen = set()
    for case in required:
        optional = {'launcher_sha256', 'driver_uuid', 'device_uuid', 'node_mask', 'components', 'min_runs', 'desktop_processes', 'kms_suites', 'standard_tokens',
                    'required_layouts', 'required_probes', 'wayland', 'wayland_readback', 'wayland_unique_frames',
                    'probe_sha256', 'observer_sha256', 'wayland_session'}
        require(isinstance(case, dict) and base <= case.keys() <= base | optional
                and all(type(case[key]) is int and 0 <= case[key] <= 65535 for key in ('vendor', 'device'))
                and all(isinstance(case[key], str) and case[key].strip() for key in ('distro', 'desktop', 'kernel'))
                and all(isinstance(case[key], str) and re.fullmatch('[a-f0-9]{64}', case[key])
                        for key in ('module', 'module_group', 'guest', 'runtime')),
                'Invalid matrix case')
        if 'launcher_sha256' in case:
            require(isinstance(case['launcher_sha256'], str) and
                    re.fullmatch('[a-f0-9]{64}', case['launcher_sha256']), 'Invalid launcher pin')
        binaries = case.get('probe_sha256', {})
        observers = case.get('observer_sha256', {})
        if 'standard_tokens' in case:
            require(case['standard_tokens'] is True and 'observer_sha256' in case,
                    'Standard tokens require pinned observers')
        if 'observer_sha256' in case:
            validate_observers(observers, observer_names(case))
        if 'probe_sha256' in case:
            require(isinstance(binaries, dict) and binaries and set(binaries) == set(probe_names(case))
                    and all(isinstance(h, str) and re.fullmatch('[a-f0-9]{64}', h)
                            for h in binaries.values()), 'Invalid probe binary pins')
        for option in ('wayland_readback', 'wayland_unique_frames'):
            if option in case:
                require(case[option] is True and case.get('wayland') is True,
                        'Readback requires a Wayland case')
        if 'wayland' in case:
            require(case['wayland'] is True, 'Expected wayland: true')
        if 'wayland_session' in case:
            require(case['wayland_session'] is True and case.get('wayland') is True
                    and isinstance(case.get('desktop_processes'), list) and len(case['desktop_processes']) == 1
                    and 'observer_sha256' in case and 'probe_sha256' in case,
                    'Wayland session requires one compositor and pinned probes and observers')
        if 'desktop_processes' in case:
            names = case['desktop_processes']
            require(valid_names(names) and names == sorted(names), 'Expected sorted unique desktop executables')
        pins = case.get('components', {})
        require(isinstance(pins, dict) and ('components' not in case or pins) and
                all(isinstance(s, str) and s.strip() for pair in pins.items() for s in pair),
                'Invalid component pins')
        count = case.get('min_runs', 1)
        require(type(count) is int and count > 0, 'Invalid run count')
        suites = case.get('kms_suites')
        if 'kms_suites' in case:
            require(isinstance(suites, list) and suites and
                    all(s in (*KMS_VARIANTS, 'standard') for s in suites) and
                    suites == sorted(set(suites)), 'Expected sorted unique KMS suites')
        requirements = case.get('required_probes', [])
        if 'required_probes' in case:
            require(isinstance(requirements, list) and requirements and
                    all(isinstance(k, str) and k in PROBE_REQUIREMENTS for k in requirements) and
                    requirements == sorted(set(requirements)), 'Expected sorted unique probe requirements')
            if suites and any(name.startswith('direct-') for name in requirements):
                require(set(suites) <= {'direct', 'direct-rgb30'},
                        'Use separate cases for direct scanout requirements and CPU suites')
            require('direct-imported' not in requirements or not
                    {'direct-live', 'direct-fb-only', 'direct-release-orders', 'direct-early-import',
                     'direct-late-import', 'direct-after-exit', 'direct-native-replay'}.intersection(requirements),
                    'Use a separate case for second-device imports')
            require('direct-live' not in requirements or not
                    {'direct-early-import', 'direct-late-import', 'direct-after-exit', 'direct-native-replay'}.intersection(requirements),
                    'Use separate cases for live and retired producers')
            require(not {'direct-early-import', 'direct-late-import'}.issubset(requirements),
                    'Use separate cases for early and late PRIME import')
            require(not {'x11-rgb24', 'x11-rgb30'}.issubset(requirements),
                    'Use separate cases for X11 root depths 24 and 30')
        layouts = case.get('required_layouts')
        if 'required_layouts' in case:
            require(layouts in (['opaque'], ['opaque', 'linear']),
                    'Require opaque transfers, optionally followed by linear transfers')
        if 'gbm-linear-plane' in requirements:
            require(not suites or suites == ['channels'],
                    'Use a separate channels case for GBM linear plane checks')
            require(not layouts or 'linear' in layouts, 'GBM linear plane checks require both layouts')
        keys = base.copy()
        for key in ('driver_uuid', 'device_uuid'):
            if key in case:
                require(isinstance(case[key], str) and re.fullmatch('[a-f0-9]{32}', case[key])
                        and case[key] != '0' * 32, f'Invalid {key} pin')
                keys.add(key)
        if 'node_mask' in case:
            require(type(case['node_mask']) is int and 0 < case['node_mask'] <= 0xffffffff,
                    'Invalid node mask pin')
            keys.add('node_mask')
        identity = json.dumps({k: v for k, v in case.items() if k != 'min_runs'}, sort_keys=True)
        require(identity not in seen, 'Duplicate matrix case, use min_runs')
        seen.add(identity)
        repetitions = {}
        for row in rows:
            if case.get('standard_tokens') and row.get('diagnostic_interactive'):
                continue
            if 'launcher_sha256' in case and row.get('launcher_sha256') != case['launcher_sha256']:
                continue
            if any(row.get('observer_sha256', {}).get(name) != digest for name, digest in observers.items()):
                continue
            if case.get('wayland_readback') and (row.get('wayland') or {}).get('samples') != 288:
                continue
            if case.get('wayland_unique_frames') and (row.get('wayland') or {}).get('distinct_patterns') != 32:
                continue
            if case.get('wayland') and not row.get('wayland'):
                continue
            if 'desktop_processes' in case and row.get('desktop_processes') != case['desktop_processes']:
                continue
            if (all(row.get(k) == case[k] for k in keys) and
                    all(row['components'].get(k) == v for k, v in pins.items())):
                # Even unpinned versions must stay constant across repeated runs.
                probes = row.get('probes') or {}
                if binaries:
                    observed = dict(probes.get('binaries', {}))
                    observed['vulkan-wayland'] = (row.get('wayland') or {}).get('binary')
                    if any(observed.get(name) != digest for name, digest in binaries.items()):
                        continue
                if any(not probes.get(PROBE_REQUIREMENTS[k]) for k in requirements):
                    continue
                if 'gbm-linear-plane' in requirements and not (
                        probes.get('channels') and probes.get('linear') and row.get('display_log_checked')):
                    continue
                if layouts and (not probes or ('linear' in layouts and
                                               not (probes.get('linear') and row.get('display_log_checked')))):
                    continue
                if suites and not (probes.get('fb_lifetime') and probes.get('atomic')
                                   and probes.get('pending_chains') is not None):
                    continue
                variant = next((s for s in KMS_VARIANTS if probes.get(s.replace('-', '_'))), 'standard')
                features = [probes.get(k) for k in (
                    'binaries', 'driver', 'x11_format', 'gbm_adapter', 'dumb_legacy', 'dumb_views', 'dumb_wide', 'dumb_rgbx', 'dumb_rgb16',
                    'dumb_after_exit', 'gbm_after_exit', 'vulkan_after_exit', 'linear', 'layout_capabilities',
                    'fb_lifetime', 'atomic', 'delayed', 'firefox', 'dri3_replay', 'xcb_frames', 'ipc_sync2',
                    'ipc_reexport_formats', 'repeated_imports')]
                # CPU suites have no Vulkan scanout queue. Compare path-specific
                # choices only within a suite, keeping the stack common to all.
                path = tuple(probes.get(k) for k in (
                    'direct_live', 'direct_import_verified', 'direct_after_exit', 'direct_late_import', 'direct_early_import',
                    'direct_multi_queue', 'direct_queue_family', 'direct_sync2', 'direct_fb_only', 'direct_recreate',
                    'direct_release_orders', 'direct_native_replay', 'direct_native_queue',
                    'gbm_fb_replay', 'gbm_linear_first', 'gbm_linear_plane', 'damage'))
                key = json.dumps([row.get('launcher_sha256'), row.get('driver_uuid'), row.get('device_uuid'),
                                  row.get('node_mask'), row.get('components'), row.get('desktop_processes'),
                                  row.get('observer_sha256'),
                                  row.get('wayland'), features],
                                 sort_keys=True)
                paths = repetitions.setdefault(key, {}).setdefault(variant, {})
                paths.setdefault(path, []).append(row['instance'])
        selected = session_progress(repetitions, suites, count)
        if progress is not None:
            progress.append(selected)
        if any(item['remaining'] for item in selected.values()):
            missing.append(case)
    return missing


STACK_FIELDS = ('distro', 'desktop', 'vendor', 'device', 'driver_uuid', 'device_uuid', 'node_mask',
                'kernel', 'module', 'module_group', 'guest', 'runtime', 'launcher_sha256')


def release_matrix(cases, full_kms=False):
    """Reject plans that could pass without evidence from the intended desktop and account."""
    require(cases, 'Release review requires a matrix')
    coverage([], cases)
    for case in cases:
        require(all(key in case for key in STACK_FIELDS), 'Release case lacks launcher or GPU identity pins')
        require(case.get('standard_tokens'), 'Release case lacks standard Windows token checks')
        require(not probe_names(case) or case.get('probe_sha256'), 'Release case lacks probe pins')
        if case.get('wayland'):
            require(case.get('wayland_session'), 'Release Wayland case lacks a paired compositor observation')
    require(len({(c['launcher_sha256'], c['runtime']) for c in cases}) == 1,
            'Release cases use different launchers or runtimes')
    for case in cases:
        pins = case.get('components', {})
        require(any(target.get('desktop_processes') and
                    all(target[key] == case[key] for key in STACK_FIELDS) and
                    all(pins.get(name, value) == value for name, value in target.get('components', {}).items())
                    for target in cases),
                f"Missing compatible desktop case for {case['distro']} on {case['kernel']} GPU {case['device_uuid']}")

    if full_kms:
        check_kms_plan(cases)


def check_kms_plan(cases):
    """Require all pattern suites and direct buffer lifetimes on each stack."""
    direct = ('direct', 'direct-rgb30')
    lifetimes = ('direct-live', 'direct-imported', 'direct-early-import', 'direct-late-import')
    required = {'standard', 'damage', *KMS_VARIANTS}
    required.update(f'{suite}/{mode}' for suite in direct for mode in lifetimes)
    targets = {}
    for case in cases:
        if not KMS_FIELDS.intersection(case):
            continue
        pins = {key: case[key] for key in STACK_FIELDS}
        pins['components'] = case.get('components', {})
        pins['binaries'] = {name: case['probe_sha256'][name] for name in KMS_BINARIES}
        pins['observers'] = {name: case['observer_sha256'][name]
                             for name in ('run-probes.py', 'check-window-patterns.ps1', 'check-graphics-tokens.ps1')}
        key = json.dumps(pins, sort_keys=True)
        covered = targets.setdefault(key, set())
        suites = case.get('kms_suites', [])
        covered.update(suites)
        needs = set(case.get('required_probes', []))
        if suites == ['pan'] and 'damage' in needs:
            covered.add('damage')
        # An unqualified direct run may exercise just one lifetime. Require
        # replay evidence on the same case as the explicit lifetime pin.
        for suite in set(direct).intersection(suites):
            for mode in needs.intersection(lifetimes):
                if {'direct-queue-replay', 'direct-recreate'} <= needs:
                    covered.add(f'{suite}/{mode}')
    require(targets, 'Full KMS review requires KMS cases')
    for key, covered in targets.items():
        pins = json.loads(key)
        missing = sorted(required - covered)
        require(not missing, f"Missing KMS coverage for {pins['distro']} {pins['desktop']} "
                f"on {pins['kernel']} GPU {pins['device_uuid']}: {', '.join(missing)}")


def desktop_gaps(rows, cases, progress=None):
    """Only count probe sessions backed by a passing desktop case on the same stack."""
    require(cases, 'Desktop coverage requires a matrix')
    targets = [case for case in cases if case.get('desktop_processes')]
    require(all('observer_sha256' in case for case in targets),
            'Pin desktop observers with prepare-graphics-matrix.py --probe-dir')
    groups = {}
    for row in rows:
        stack = [row.get(k) for k in STACK_FIELDS] + [row['components']]
        groups.setdefault(json.dumps(stack, sort_keys=True), []).append(row)
    witnessed = []
    for group in groups.values():
        # Evaluate the complete process case, including version pins, Wayland
        # feedback and repetitions, before crediting independent KMS sessions.
        if any(not coverage(group, [case]) for case in targets):
            witnessed.extend(group)
    return coverage(witnessed, cases, progress)


def inspect_matrix_run(directory, matrix_probes, *, release, patterns=False, probes=False,
                       require_linear=False, require_input=False):
    """Apply the same receipt checks to release review and session planning."""
    if matrix_probes and any((directory / name).is_file() for name in ('gpu-kms.json', 'gpu-x11.json')):
        probes = True
    row = inspect(directory, patterns, probes, require_linear)
    if release:
        require(not row.get('diagnostic_interactive'), 'Interactive window samples are diagnostic only')
        require('check-graphics-tokens.ps1' in row['observer_sha256'], 'Missing standard Windows token evidence')
        require(row['display_log_checked'], 'Missing native display log')
        if probes or row.get('desktop_processes') or row.get('wayland'):
            require(row.get('loaded_modules_verified') is True, 'Missing live module build notes')
    require(not (release or require_input) or row['input_attached'], 'Missing input attachment evidence')
    return row


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directories', nargs='+', type=Path)
    parser.add_argument('--patterns', action='store_true', help='Require independent KMS and WSI client samples')
    parser.add_argument('--probes', action='store_true', help='Require the Guest probe suites and client samples')
    parser.add_argument('--require-linear', action='store_true', help='Require both layouts and the full probe suite')
    parser.add_argument('--require-fenced', action='store_true', help='Require pending explicit and implicit KMS commits')
    parser.add_argument('--require-unorm16', action='store_true', help='Require four 64 bpp linear KMS samples')
    parser.add_argument('--require-indexed', action='store_true', help='Require palette-only C8 scanout')
    parser.add_argument('--require-handoff', action='store_true', help='Require active framebuffer handoff')
    parser.add_argument('--require-damage', action='store_true', help='Require disjoint and full DIRTYFB on a panned framebuffer')
    parser.add_argument('--require-pan', action='store_true', help='Require visible KMS panning and bounds checks')
    parser.add_argument('--require-packed', action='store_true', help='Require visible 15/16/24-bit KMS patterns')
    parser.add_argument('--require-direct-rgb30', action='store_true', help='Require four Vulkan RGB30 scanouts')
    parser.add_argument('--require-rgb30', action='store_true', help='Require visible depth 30 KMS patterns')
    parser.add_argument('--require-channels', action='store_true', help='Require RGB channel order and GBM framebuffer checks')
    parser.add_argument('--require-layouts', action='store_true', help='Require per-format DMA-BUF modifier queries')
    depth = parser.add_mutually_exclusive_group()
    depth.add_argument('--require-x11-rgb24', action='store_true', help='Require depth-24 TrueColor DRI3 and Vulkan XCB')
    depth.add_argument('--require-x11-rgb30', action='store_true', help='Require depth-30 TrueColor DRI3 and Vulkan XCB')
    parser.add_argument('--require-dri3-replay', action='store_true', help='Require DRI3 second-client readback after GBM re-export')
    parser.add_argument('--require-xcb-frames', action='store_true', help='Require 32 distinct XCB frames and 288 matching pixels')
    parser.add_argument('--require-direct-native-replay', action='store_true', help='Require native completion before and after framebuffer recreation')
    parser.add_argument('--require-direct-late-import', action='store_true', help='Require first PRIME import after producer exit')
    parser.add_argument('--require-direct-after-exit', action='store_true', help='Require direct scanout after Vulkan producer exit')
    parser.add_argument('--require-direct-recreate', action='store_true', help='Require GETFB2 and PRIME framebuffer reconstruction')
    parser.add_argument('--require-direct-fb-only', action='store_true', help='Require direct scanout after releasing producer and importer references')
    parser.add_argument('--require-direct', action='store_true', help='Require direct Vulkan KMS patterns')
    parser.add_argument('--require-vulkan-after-exit', action='store_true', help='Require readback after producer exit')
    parser.add_argument('--require-vulkan-ipc-sync2', action='store_true', help='Require synchronization2 across all cross-process image transfers')
    parser.add_argument('--require-gbm-fb-replay', action='store_true',
                        help='Require implicit ADDFB2 and reuse of GETFB2 output on every GBM framebuffer')
    parser.add_argument('--require-gbm-linear-plane', action='store_true',
                        help='Require linear GBM framebuffer geometry rejection and recovery')
    parser.add_argument('--require-gbm-linear-first', action='store_true',
                        help='Require rejection of LINEAR before native GBM framebuffer registration')
    parser.add_argument('--require-gbm-after-exit', action='store_true', help='Require import after producer exit')
    parser.add_argument('--require-gbm-implicit-rgb30', action='store_true', help='Require four implicit RGB30 GBM framebuffers')
    parser.add_argument('--require-gbm-rgb30', action='store_true', help='Require four shared RGB30 GBM framebuffers')
    parser.add_argument('--require-clean-patterns', action='store_true', help='Require timed window samples with no mismatches or unavailable points')
    parser.add_argument('--require-dumb-rgbx', action='store_true', help='Require two 24 bpp and eight 32 bpp views')
    parser.add_argument('--require-dumb-wide', action='store_true', help='Require 64 bpp UNORM16 PRIME recovery and four views')
    parser.add_argument('--require-dumb-after-exit', action='store_true', help='Require isolated PRIME and framebuffer-only recovery at 16, 24 and 32 bpp')
    parser.add_argument('--require-gbm-implicit', action='store_true', help='Require four implicit GBM scanout formats')
    parser.add_argument('--require-atomic', action='store_true', help='Require atomic KMS and explicit sync')
    parser.add_argument('--require-pending', action='store_true', help='Require an unsignalled DMA-BUF fence before a KMS commit')
    parser.add_argument('--require-delayed', action='store_true', help='Require a delayed Vulkan write for every layout')
    parser.add_argument('--require-firefox', action='store_true', help='Require Firefox core and compatibility WebGPU receipts')
    parser.add_argument('--require-input-attachment', action='store_true',
                        help='Require matching listener, Guest association and input window attachment')
    parser.add_argument('--require-wayland-readback', action='store_true', help='Require all 288 swapchain samples')
    parser.add_argument('--require-wayland-unique-frames', action='store_true', help='Require 32 distinct Wayland readback patterns')
    parser.add_argument('--require-wayland', action='store_true', help='Require native Wayland presentation feedback')
    parser.add_argument('--require-desktop-coverage', action='store_true',
                        help='Require a pinned desktop process case for each tested stack in the matrix')
    parser.add_argument('--matrix', type=Path, help='JSON array of required release cases')
    parser.add_argument('--full-kms', action='store_true', help='Require every KMS suite per release target')
    parser.add_argument('--release', action='store_true',
                        help='Require one pinned build, standard Windows tokens and matching desktop evidence')
    args = parser.parse_args()
    try:
        cases = read(args.matrix) if args.matrix else []
        require(not args.matrix or isinstance(cases, list) and cases, 'Empty matrix')
        require(not args.full_kms or args.release, '--full-kms requires --release')
        if args.release:
            release_matrix(cases, full_kms=args.full_kms)
            args.require_desktop_coverage = True
        require(not args.require_desktop_coverage or cases, 'Desktop coverage requires a matrix')
        matrix_probes = any(isinstance(case, dict) and KMS_FIELDS & case.keys()
                            for case in cases)
        runs = []
        rejected = []
        for directory in args.directories:
            try:
                probes = any((args.probes, args.require_clean_patterns, args.require_dumb_rgbx, args.require_dumb_wide, args.require_dumb_after_exit,
                              args.require_linear, args.require_fenced, args.require_pan, args.require_damage, args.require_handoff, args.require_unorm16, args.require_indexed, args.require_packed,
                              args.require_xcb_frames, args.require_channels, args.require_layouts, args.require_direct, args.require_direct_fb_only, args.require_direct_recreate, args.require_direct_after_exit, args.require_direct_native_replay, args.require_direct_late_import, args.require_dri3_replay, args.require_x11_rgb24, args.require_x11_rgb30, args.require_gbm_implicit,
                              args.require_gbm_rgb30, args.require_gbm_implicit_rgb30,
                              args.require_gbm_after_exit, args.require_gbm_fb_replay, args.require_gbm_linear_plane, args.require_gbm_linear_first, args.require_vulkan_after_exit, args.require_vulkan_ipc_sync2,
                              args.require_atomic, args.require_rgb30, args.require_direct_rgb30,
                              args.require_pending, args.require_delayed, args.require_firefox))
                row = inspect_matrix_run(directory, matrix_probes, release=args.release,
                                         patterns=args.patterns, probes=probes,
                                         require_linear=args.require_linear or args.require_gbm_linear_plane,
                                         require_input=args.require_input_attachment or args.require_desktop_coverage)
                require(not args.require_wayland_readback or (row['wayland'] or {}).get('samples') == 288,
                        'Missing Wayland readback')
                require(not args.require_wayland_unique_frames or (row['wayland'] or {}).get('distinct_patterns') == 32,
                        'Missing distinct Wayland frames')
                require(not args.require_wayland or row['wayland'], 'Missing Wayland WSI coverage')
                require(not args.require_dumb_rgbx or row['probes']['dumb_rgbx'], 'Missing 24/32 bpp dumb views')
                require(not args.require_dumb_wide or row['probes']['dumb_wide'], 'Missing 64 bpp dumb views')
                require(not args.require_dumb_after_exit or row['probes']['dumb_after_exit'],
                        'Missing cross-process dumb framebuffer coverage')
                require(not args.require_clean_patterns or row['probes'].get('clean_patterns'),
                        'Missing clean window observations after first presentation')
                require(not args.require_fenced or row['probes']['fenced'], 'Missing nonblocking KMS dependencies')
                require(not args.require_unorm16 or row['probes']['unorm16'], 'Missing UNORM16 scanout')
                require(not args.require_indexed or row['probes']['indexed'], 'Missing C8 scanout')
                require(not args.require_handoff or row['probes']['handoff'], 'Missing framebuffer handoff')
                require(not args.require_damage or row['probes']['damage'], 'Missing panned framebuffer damage')
                require(not args.require_pan or row['probes']['pan'], 'Missing framebuffer panning')
                require(not args.require_packed or row['probes']['packed'], 'Missing packed KMS patterns')
                require(not args.require_direct_rgb30 or row['probes']['direct_rgb30'], 'Missing GPU RGB30 scanout')
                require(not args.require_rgb30 or row['probes']['rgb30'], 'Missing depth 30 KMS patterns')
                require(not args.require_channels or row['probes']['channels'], 'Missing channel and GBM format coverage')
                require(not args.require_layouts or row['probes']['layout_capabilities'], 'Missing DMA-BUF modifier queries')
                require(not args.require_x11_rgb24 or row['probes']['x11_rgb24'], 'Missing RGB24 X11 coverage')
                require(not args.require_x11_rgb30 or row['probes']['x11_rgb30'], 'Missing RGB30 X11 coverage')
                require(not args.require_dri3_replay or row['probes']['dri3_replay'], 'Missing DRI3 second-client readback')
                require(not args.require_xcb_frames or row['probes']['xcb_frames'], 'Missing per-frame XCB readback')
                require(not args.require_direct_native_replay or row['probes'].get('direct_native_replay'),
                        'Missing native framebuffer replay')
                require(not args.require_direct_late_import or row['probes']['direct_late_import'],
                        'Missing first PRIME import after producer exit')
                require(not args.require_direct_after_exit or row['probes']['direct_after_exit'], 'Missing direct scanout after producer exit')
                require(not args.require_direct_recreate or row['probes']['direct_recreate'], 'Missing GETFB2 and PRIME reconstruction')
                require(not args.require_direct_fb_only or row['probes']['direct_fb_only'], 'Missing framebuffer-only direct scanout')
                require(not args.require_direct or row['probes']['direct'], 'Missing direct Vulkan scanout')
                require(not args.require_vulkan_ipc_sync2 or row['probes']['ipc_sync2'],
                        'Missing synchronization2 after producer exit')
                require(not args.require_vulkan_after_exit or row['probes']['vulkan_after_exit'],
                        'Missing Vulkan readback after producer exit')
                require(not args.require_gbm_fb_replay or row['probes']['gbm_fb_replay'],
                        'Missing GBM GETFB2 replay')
                require(not args.require_gbm_linear_plane or row['probes']['gbm_linear_plane'],
                        'Missing GBM linear plane checks')
                require(not args.require_gbm_linear_first or row['probes']['gbm_linear_first'],
                        'Missing GBM linear-first checks')
                require(not args.require_gbm_after_exit or row['probes']['gbm_after_exit'],
                        'Missing GBM import after producer exit')
                require(not args.require_gbm_implicit_rgb30 or row['probes']['gbm_implicit_rgb30'], 'Missing implicit RGB30 GBM formats')
                require(not args.require_gbm_rgb30 or row['probes']['gbm_rgb30'], 'Missing shared RGB30 GBM formats')
                require(not args.require_gbm_implicit or row['probes']['gbm_implicit'], 'Missing implicit GBM formats')
                require(not args.require_atomic or row['probes']['atomic'], 'Missing atomic KMS coverage')
                require(not args.require_pending or row['probes']['pending_chains'], 'No pending DMA-BUF fence observed')
                require(not args.require_delayed or row['probes']['delayed'], 'No delayed Vulkan write observed')
                require(not args.require_firefox or row['probes']['firefox'], 'Missing Firefox WebGPU coverage')
                runs.append(row)
            except (KeyError, TypeError, ValueError, OSError) as exc:
                rejected.append(dict(directory=directory.name, reason=str(exc)))
        progress = []
        gaps = coverage(runs, cases, progress)
        desktop_progress = [] if args.require_desktop_coverage else None
        desktop_missing = desktop_gaps(runs, cases, desktop_progress) if args.require_desktop_coverage else None
        print(json.dumps({'scope': 'first frame, display fit and resource retirement',
                          'matrix_progress': progress, 'desktop_coverage_progress': desktop_progress,
                          'desktop_coverage_missing': desktop_missing,
                          'matrix_checked': bool(cases), 'release_checks': args.release, 'full_kms': args.full_kms,
                          'runs': runs, 'missing': gaps, 'rejected': rejected}, indent=2))
        raise SystemExit(1 if gaps or rejected or desktop_missing else 0)
    except (KeyError, TypeError, ValueError, OSError) as exc:
        parser.error(str(exc))
