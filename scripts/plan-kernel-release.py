#!/usr/bin/env python3
"""Build changed targets and carry verified binaries into a complete release."""
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import tempfile
import time

from kernel_build_generation import ROOT, generation
from kernel_release_selection import TAG

HERE = Path(__file__).resolve().parent
review = runpy.run_path(str(HERE / 'review-kernel-source-materials.py'))
discovery = runpy.run_path(str(HERE / 'discover-kernel-series.py'))
REPO = 'WSLd-wsx/wsld'


def compile_inputs(records):
    # Keep the original runner and its evidence for an existing binary.
    # Runner image updates alone must not rotate loaded module identities.
    publication = {'@runner-dependencies', '.github/workflows/kernel-modules-build.yml',
                   'scripts/plan-kernel-release.py', 'scripts/discover-kernel-series.py',
                   'scripts/kernel_build_generation.py'}
    return {k: v for k, v in records.items()
            if k not in publication and not k.startswith('core/guest/')}


class Release:
    def __init__(self, release, cache):
        self.tag = release['tag_name']
        self.run = '-'.join(TAG.fullmatch(self.tag).groups())
        self.assets = {a['name']: a for a in release['assets']}
        if len(self.assets) != len(release['assets']):
            raise ValueError('Duplicate release asset')
        self.cache = cache
        cache.mkdir()

    def fetch(self, name):
        if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]+', name):
            raise ValueError('Unsafe release asset name')
        asset = self.assets[name]
        path = self.cache / name
        if not path.exists():
            # Interrupted downloads must never become cache hits.
            for attempt in range(3):
                with tempfile.TemporaryDirectory(dir=self.cache) as temp:
                    try:
                        subprocess.run(['gh', 'release', 'download', self.tag, '--repo', REPO,
                                        '--pattern', name, '--dir', temp], check=True, timeout=600)
                    except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
                        if attempt == 2:
                            raise
                        time.sleep(2 ** attempt)
                        continue
                    (Path(temp) / name).rename(path)
                    break
        if (path.is_symlink() or not path.is_file() or path.stat().st_size != asset['size']
                or 'sha256:' + review['sha'](path) != asset['digest']):
            raise ValueError('Release asset identity mismatch: ' + name)
        return path

    def unchanged(self, item, inputs):
        version = item['version']
        source = json.loads(self.fetch(f'source-materials-{version}-{self.run}.json').read_bytes())
        if (source['kernel_source']['tag'] != item['tag']
                or source['kernel_source']['commit'] != source['kernel_source_commit']
                or source['kernel_source']['repository'] != 'https://github.com/microsoft/WSL2-Linux-Kernel'):
            raise ValueError('Published kernel source identity mismatch')
        descriptor = source['recorded_build_inputs']
        self.fetch(descriptor['asset'])
        recorded = review['inputs_export'].verify(
            review['asset'](self.cache, descriptor), source['build_generation'])
        if compile_inputs(recorded['inputs']) != compile_inputs(inputs):
            return False
        upstream = discovery['tag_commit'](item['tag'], 'microsoft/WSL2-Linux-Kernel')
        return source['kernel_source_commit'] == upstream

    def stage(self, version, run, directory):
        old = f'{version}-{self.run}'
        new = f'{version}-{run}'
        directory.mkdir(parents=True)
        sums = self.fetch('SHA256SUMS-' + old)
        names = set()
        for line in sums.read_text().splitlines():
            match = re.fullmatch(r'([0-9a-f]{64})  \./([A-Za-z0-9][A-Za-z0-9._-]+)', line)
            if not match or match[2] in names:
                raise ValueError('Invalid or duplicate release checksum')
            digest, name = match.groups()
            names.add(name)
            path = self.fetch(name)
            if self.assets[name]['digest'] != 'sha256:' + digest:
                raise ValueError('Published checksum mismatch: ' + name)
            shutil.copyfile(path, directory / name)

        # Only the release-scoped filenames change. Preserve the original build
        # generation, module metadata, source archives and review binding.
        for prefix in ('modules_', 'source-materials-', 'source-review-'):
            (directory / f'{prefix}{old}.json').rename(directory / f'{prefix}{new}.json')
        manifest = directory / f'source-materials-{new}.json'
        source = json.loads(manifest.read_bytes())
        if source['source_review']['asset'] != f'source-review-{old}.json':
            raise ValueError('Unexpected source review reference')
        source['source_review']['asset'] = f'source-review-{new}.json'
        source.setdefault('original_kernel_release', self.tag)
        manifest.write_text(json.dumps(source, sort_keys=True, indent=2) + '\n')
        previous = json.loads(review['asset'](directory, source['source_review']).read_bytes())
        review['asset'](directory, source['snapshot_evidence'])
        metadata = directory / f'modules_{new}.json'
        checked = review['report'](directory, manifest, metadata)
        if (checked['binding'] != previous['binding'] or checked['binding']['kernel_version'] != version
                or source['module_archive']['asset'] != f'modules_{version}.tar.gz'
                or previous['source_correspondence_verified'] is not True):
            raise ValueError('Reused source review does not match the module')
        checks = ''.join(f"{review['sha'](p)}  ./{p.name}\n" for p in sorted(directory.iterdir()))
        (directory / ('SHA256SUMS-' + new)).write_text(checks)


def plan(items, previous, inputs, force, work, run):
    build = []
    for item in items:
        if force or item['missing'] or not previous.unchanged(item, inputs):
            build.append(item)
    def write(name, targets):
        (work / name).write_text(''.join(f"{t['tag']}\t{t['version']}\n" for t in targets))
    write('wsx-targets.tsv', build)
    write('wsx-complete.tsv', items)
    for item in items:
        version = item['version']
        if item in build:
            action = 'Build'
        elif build:
            previous.stage(version, run, work / 'wsx-rebuilt-kernels' / version)
            action = 'Reuse verified assets from ' + previous.tag
        else:
            action = 'Already published'
        releases = ', '.join(r['tag'] + (' (preview)' if r['prerelease'] else ' (stable)')
                             for r in item['wsl_releases'])
        if not releases:
            releases = 'Latest stable upstream kernel' if item.get('latest_stable') else 'Previously published'
        print(f'| {releases} | {version} | {action} |')


if __name__ == '__main__':
    work = Path(os.environ['RUNNER_TEMP'])
    run = os.environ['GITHUB_RUN_ID'] + '-' + os.environ['GITHUB_RUN_ATTEMPT']
    if os.environ['GITHUB_REPOSITORY'] != REPO or not re.fullmatch(r'[0-9]+-[0-9]+', run):
        raise ValueError('Unexpected release identity')
    items = json.loads((work / 'wsx-targets.json').read_bytes())
    release = json.loads((work / 'wsx-previous.json').read_bytes())
    previous = Release(release, work / 'wsx-previous') if release else None
    print('### WSL release and kernel coverage')
    print('| WSL versions | Kernel package | Action |')
    print('| --- | --- | --- |')
    plan(items, previous, generation(ROOT)[1], os.environ['REBUILD_EXISTING'] == 'true', work, run)
