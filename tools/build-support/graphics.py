#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Link and sign the native Metal bundle and compile its firmware loader and probe."""
import argparse
import os
from pathlib import Path
import plistlib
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


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--air-cache-sha256')
    args = parser.parse_args()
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
    cache_pack = BASE / 'air-cache/air-cache.nmpack'
    extra = []
    if args.air_cache_sha256:
        extra = ['--air-cache-pack', cache_pack, '--air-cache-sha256', args.air_cache_sha256]
    run(sys.executable, USERLAND / 'metal/prepare-bundle.py', template.parent, plugin,
        GFX / 'NativeAdrenoMetal.bundle', '--signer', SIGNER, *extra)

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
