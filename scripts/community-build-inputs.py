#!/usr/bin/env python3
"""Record or verify the inputs to a locally tested Community build."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import zipfile


def file_hash(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def inventory_hash(path):
    lines = path.read_text(encoding='utf-8-sig').splitlines()
    if not lines or any(not line.strip() for line in lines):
        raise ValueError(f'Missing or invalid dependency inventory: {path.name}')
    return hashlib.sha256(('\n'.join(sorted(lines)) + '\n').encode()).hexdigest()


def capture(args):
    def git(*argv):
        return subprocess.check_output(['git', '-C', str(args.source), *argv], text=True).strip()

    for entry in git('ls-files', '--eol').splitlines():
        attributes, _, name = entry.partition('\t')
        if name.endswith(('.sh', '.py', '.patch')) and any(
                mode in attributes.split() for mode in ('w/crlf', 'w/mixed')):
            raise ValueError(f'Cross-platform source must use LF: {name}')
    if git('status', '--porcelain', '--untracked-files=no'):
        raise ValueError('Community build requires a clean tracked checkout')
    venus = json.loads((args.venus / 'build-manifest.json').read_bytes())
    tools = json.loads((args.evidence / 'community-build-toolchain.json').read_text(encoding='utf-8-sig'))
    index = json.loads((args.kernel_modules / 'index.json').read_bytes())
    kernels = {}
    for module in index['modules']:
        name = module['archive']
        if not re.fullmatch(r'modules_[A-Za-z0-9.-]+\.tar\.gz', name) or name in kernels:
            raise ValueError('Invalid or duplicate kernel archive name')
        kernels[name] = file_hash(args.kernel_modules / name)
        if kernels[name] != module['sha256']:
            raise ValueError(f'Kernel archive digest differs from its index: {name}')
    if not kernels:
        raise ValueError('No staged kernel modules')
    if not re.fullmatch(r'[0-9]+\.[0-9]+\.[0-9]+', tools['version']):
        raise ValueError('Invalid executable product version')
    if tools['source'] != git('rev-parse', 'HEAD'):
        raise ValueError('Executable build source differs from the current checkout')
    with zipfile.ZipFile(args.package) as package:
        paths = sorted(item.filename for item in package.infolist() if not item.is_dir())
        if not paths or len(paths) != len(set(paths)):
            raise ValueError('Invalid Community ZIP file inventory')
    return {
        'schema_version': 1,
        'source': tools['source'],
        'version': tools['version'],
        'toolchain': {key: tools[key] for key in ('rustc', 'cargo', 'msvc', 'msvc_compiler_sha256',
                                                  'msvc_linker_sha256', 'windows_sdk', 'windows_platform')},
        'cargo_lock_sha256': hashlib.sha256(subprocess.check_output(
            ['git', '-C', str(args.source), 'show', 'HEAD:community/Cargo.lock'])).hexdigest(),
        'package_layout_sha256': hashlib.sha256(json.dumps(paths, ensure_ascii=True).encode()).hexdigest(),
        'host_tag': args.host_tag,
        'host_sha256': file_hash(args.runtime),
        'kernel_tag': args.kernel_tag,
        'kernel_modules': kernels,
        'service_build_platform_sha256': inventory_hash(args.service / 'wsx-service-build-platform.tsv'),
        'service_packages_sha256': inventory_hash(args.service / 'wsx-service-packages.tsv'),
        'venus_build_container': (args.venus / 'build-container.txt').read_text().strip(),
        'venus_packages_sha256': inventory_hash(args.venus / 'arch-build-packages.txt'),
        'venus_mesa_sha256': venus['mesa_archive_sha256'],
        'venus_patch_sha256': venus['patch_sha256'],
    }


def verify(actual, tested):
    expected = dict(tested)
    tested_zip = expected.pop('tested_zip_sha256', '')
    if not re.fullmatch(r'[0-9a-f]{64}', tested_zip):
        raise ValueError('Missing locally tested ZIP SHA-256')

    # The Windows build is provenance. The compiler, linker and SDK are inputs.
    def comparable(record):
        toolchain = dict(record['toolchain'])
        toolchain.pop('windows_platform', None)
        return dict(record, toolchain=toolchain)

    actual, expected = comparable(actual), comparable(expected)
    mismatches = sorted(key for key in actual.keys() | expected.keys()
                        if actual.get(key) != expected.get(key))
    if mismatches:
        raise ValueError('Community build inputs differ: ' + ', '.join(mismatches))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('source', 'evidence', 'runtime', 'kernel-modules', 'service', 'venus', 'package'):
        parser.add_argument('--' + name, required=True, type=Path)
    parser.add_argument('--host-tag', required=True)
    parser.add_argument('--kernel-tag', required=True)
    parser.add_argument('--expected', type=Path)
    args = parser.parse_args()
    actual = capture(args)
    if args.expected:
        verify(actual, json.loads(args.expected.read_text(encoding='utf-8-sig')))
        print('Community build inputs match the locally tested build')
    else:
        actual['tested_zip_sha256'] = file_hash(args.package)
        print(json.dumps(actual, separators=(',', ':'), sort_keys=True))


if __name__ == '__main__':
    main()
