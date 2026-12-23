#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Link and sign the native Metal bundle and compile its firmware loader and probe."""
import hashlib
import os
from pathlib import Path
import plistlib
import runpy
import struct
import subprocess
import sys

PROJECT = Path('/project')
USERLAND = PROJECT / 'userland'
BASE = Path('/build')
NATIVE_METAL = BASE / 'native-metal'
GFX = BASE / 'graphics'
SDK = Path(os.environ['MACOS_SDK'])
CC = Path('/usr/lib/llvm-21/bin/clang')
LD = Path('/opt/apple-toolchain/bin/aarch64-apple-darwin-ld')
SIGNER = Path('/usr/local/bin/rcodesign')


def run(*args):
    subprocess.run([str(a) for a in args], check=True)


def link(target, objects, flags):
    run(LD, '-arch', 'arm64e', '-platform_version', 'macos', '14.0', '26.1',
        '-syslibroot', SDK, *flags, '-o', target, *objects)


def validate_air(directory):
    # air_cache.cpp serialize_entry: first 96 header bytes and payload are checksummed together.
    entries = 0
    for path in directory.rglob('*'):
        if path.is_symlink():
            raise ValueError(f'unexpected AIR symlink: {path}')
        if path.is_dir():
            continue
        data = path.read_bytes()
        key = data[64:96].hex()
        if (len(data) <= 128 or path != directory / key[:2] / key[2:4] / (key + '.nmir3')
                or struct.unpack_from('<5I', data) != (0x43414D4E, 12, 6, 0x44050001, len(data) - 128)
                or hashlib.sha256(data[:96] + data[128:]).digest() != data[96:128]):
            raise ValueError(f'invalid A830 AIR entry: {path}')
        entries += 1
    if not entries:
        raise ValueError('QuartzCore produced no A830 AIR entries')
    return entries


def main():
    GFX.mkdir(exist_ok=True)
    template = GFX / 'template/NativeAdrenoMetal.bundle/Contents'
    (template / 'MacOS').mkdir(parents=True, exist_ok=True)
    info = dict(CFBundleIdentifier='org.erhai.NativeAdrenoMetal', CFBundleExecutable='NativeAdrenoMetal',
                CFBundlePackageType='BNDL', CFBundleVersion='1', CFBundleShortVersionString='1',
                NSPrincipalClass='NativeAdrenoMetalDevice', CFBundleSupportedPlatforms=['MacOSX'],
                LSMinimumSystemVersion='14.0')
    (template / 'Info.plist').write_bytes(plistlib.dumps(info))
    plugin = NATIVE_METAL / 'NativeAdrenoMetal'
    if not plugin.is_file():
        raise FileNotFoundError(plugin)
    if 'ERHAI_AIR_WORK' in os.environ:
        work = Path(os.environ['ERHAI_AIR_WORK'])
        seed = template / 'Resources/air-cache'
        native = runpy.run_path(str(PROJECT / 'tools/build-support/native-metal.py'))
        native['seed_air'](work / 'mesa', work / 'default.metallib', seed)
        print(f'QuartzCore A830 AIR seed: {validate_air(seed)} entries')
    run(sys.executable, USERLAND / 'metal/prepare-bundle.py', template.parent, plugin,
        GFX / 'NativeAdrenoMetal.bundle', '--signer', SIGNER)

    flags = ['-target', 'arm64e-apple-macos14.0', '-isysroot', SDK, '-O2', '-Wall', '-Wextra', '-Werror']
    run('/usr/bin/ccache', CC, *flags, '-c', USERLAND / 'firmware-loader/main.c', '-o', GFX / 'firmware.o')
    run('/usr/bin/ccache', CC, *flags, '-fobjc-arc', '-fblocks', '-c', USERLAND / 'metal-probe/main.m', '-o', GFX / 'probe.o')
    run('/usr/bin/ccache', CC, *flags, '-fobjc-arc', '-c', USERLAND / 'metal-probe/registry.m', '-o', GFX / 'registry.o')
    link(GFX / 'adreno-firmware', [GFX / 'firmware.o', '-framework', 'CoreFoundation', '-framework', 'IOKit', '-lSystem'],
         ['-e', '_main'])
    run(SIGNER, 'sign', '--config-file', '/dev/null', '--binary-identifier', 'org.unixnu.adreno-firmware',
        GFX / 'adreno-firmware')
    link(GFX / 'erhai-metal-probe', [GFX / 'probe.o', GFX / 'registry.o', '-lz', '-framework', 'Foundation',
         '-framework', 'Metal', '-framework', 'IOKit', '-framework', 'IOSurface', '-framework', 'Security',
         '-framework', 'CoreFoundation', '-lobjc', '-lSystem'], ['-e', '_main'])
    run(SIGNER, 'sign', '--config-file', '/dev/null', '--binary-identifier', 'org.erhai.metal-probe',
        GFX / 'erhai-metal-probe')


if __name__ == '__main__':
    main()
