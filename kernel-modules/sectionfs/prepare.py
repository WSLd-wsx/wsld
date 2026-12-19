#!/usr/bin/env python3
"""Materialize the validated SectionFS changes against explicit module inputs."""
from pathlib import Path
import argparse
import hashlib
import json
import shutil
import subprocess

root = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('reference', type=Path, help='reference-6.18 module sources')
parser.add_argument('output', type=Path, help='new directory outside the input')
parser.add_argument('--kernel', type=Path, help='matching WSL source tree for the four target DRM helpers')
args = parser.parse_args()
out = args.output.resolve()
source = args.reference.resolve(strict=True)
if out.is_relative_to(source) or out.is_relative_to(root):
    parser.error('Use an independent output directory')
out.mkdir()
shutil.copytree(source/'graphics-module', out, dirs_exist_ok=True)
shutil.copytree(source/'owner-module', out/'owner')
manifest = json.loads((root/'patches/inputs.json').read_text())

def check(index):
    for name, hashes in manifest.items():
        if hashlib.sha256((out/name).read_bytes()).hexdigest() != hashes[index]:
            raise ValueError(f'Unexpected source for {name}. Review upstream changes first.')

check(0)
patches = sorted((root/'patches').glob('*.patch'))
if len(patches) != 5 or not patches[2].name.startswith('0003-') or not patches[4].name.startswith('0005-'):
    raise ValueError('Unexpected Guest patch series')
for patch in patches:
    if patch == patches[2]:
        check(1)
    subprocess.run(['patch','--batch','--forward','--fuzz=0','-p1','-i',str(patch)],
                   cwd=out, check=True)
check(-1)
# Use the same unmodified target DRM helpers as wsld's versioned module builder.
if args.kernel:
    drm = args.kernel.resolve(strict=True) / 'drivers/gpu/drm'
    for name in ('drm_file.c', 'drm_client_event.c', 'drm_modeset_helper.c', 'drm_fb_helper.c'):
        helper = drm / name
        if helper.is_symlink() or not helper.is_file():
            raise ValueError(f'Missing target DRM helper {name}')
        shutil.copyfile(helper, out/'kms'/name)
shutil.copytree(root/'provider', out, dirs_exist_ok=True)
print('Prepared verified SectionFS module sources for an offline Kbuild')
