#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Assemble the complete native Metal bundle, then seal it with the development signature."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import shutil
import subprocess
import tempfile


def prepare(template, plugin, output, signer, turnip=None, air_cache_pack=None, air_cache_sha256=None):
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as scratch:
        work = Path(scratch)
        assembled = work / 'assembled' / output.name
        shutil.copytree(template, assembled, symlinks=True)
        contents = assembled / 'Contents'
        info = plistlib.loads((contents / 'Info.plist').read_bytes())
        build = hashlib.sha256()
        members = [(plugin, info['CFBundleExecutable'])]
        if turnip is not None:
            members.append((turnip, 'libvulkan_freedreno.dylib'))
        for src, name in members:
            dest = contents / 'MacOS' / name
            shutil.copy2(src, dest)
            build.update(dest.read_bytes())

        # The shader-cache client compares this resource across builds. Compute it
        # before sealing so it identifies the native link inputs without a hash cycle.
        resources = contents / 'Resources'
        resources.mkdir(exist_ok=True)
        metadata = {'metal_source_sha256': build.hexdigest()}
        if air_cache_pack is not None:
            pack = Path(air_cache_pack)
            if not pack.is_file():
                raise FileNotFoundError(pack)
            dest = resources / 'air-cache.nmpack'
            shutil.copyfile(pack, dest)
            metadata['air_cache_sha256'] = hashlib.sha256(dest.read_bytes()).hexdigest()
            if air_cache_sha256 is not None and metadata['air_cache_sha256'] != air_cache_sha256:
                raise ValueError('AIR pack digest mismatch before signing')
        (resources / 'gpu-build.json').write_text(json.dumps(metadata) + '\n')
        # Sign nested code first so its final CDHash and requirement enter CodeResources.
        signed = work / output.name
        subprocess.run([signer, 'sign', '--config-file', '/dev/null', assembled, signed], check=True, umask=0o022)
        if not (signed / 'Contents/_CodeSignature/CodeResources').is_file():
            raise ValueError('signer produced no resource seal')
        for member in assembled.rglob('*'):
            rel = member.relative_to(assembled)
            dest = signed / rel
            if member.is_symlink():
                if not dest.is_symlink() or dest.readlink() != member.readlink():
                    raise ValueError(f'signing did not preserve symlink {rel}')
            elif not dest.exists() or member.is_dir() != dest.is_dir():
                raise ValueError(f'signing did not preserve bundle member {rel}')
        backup = work / 'previous'
        if output.exists():
            output.rename(backup)
        try:
            signed.rename(output)
        except OSError:
            if backup.is_symlink() or backup.exists():
                backup.rename(output)
            raise


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    for arg in ('template', 'plugin', 'output'):
        p.add_argument(arg, type=Path)
    p.add_argument('--turnip', type=Path, help='legacy Turnip dylib to place beside the plugin')
    p.add_argument('--air-cache-sha256')
    p.add_argument('--air-cache-pack', type=Path, help='read-only AIR seed cache pack to seal in Resources')
    p.add_argument('--signer', default='rcodesign')
    args = p.parse_args()
    prepare(args.template, args.plugin, args.output, args.signer, turnip=args.turnip,
            air_cache_pack=args.air_cache_pack, air_cache_sha256=args.air_cache_sha256)
