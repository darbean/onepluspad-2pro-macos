#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the vendored BapiGso NativeMetal A830 tree and the prerequisites for building its bundle."""
from pathlib import Path
import re
import shutil
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[2]
TREE = ROOT / 'userland/nativemetal'
PIN = tomllib.loads((ROOT / 'pins/native-metal.lock.toml').read_text())


def main():
    commit = PIN['source']['commit']
    origin = (TREE / 'ORIGIN.toml').read_text()
    if f'commit = "{commit}"' not in origin:
        raise SystemExit('ORIGIN.toml does not name the pinned NativeMetal commit')
    required = (
        'objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm',
        'cpp/pm4-a740/src/emitter.cpp',
        'cpp/air-to-nir/src/air_to_nir.cpp',
        'cpp/compiler-shim/src/compiler_shim.cpp',
        'rust/native-metal-v2-ffi/src/lib.rs',
        'rust/backend-xnu-adreno/src/transport.rs',
        'tools/nm-gpubench/nm_gpubench.mm',
    )
    missing = [name for name in required if not (TREE / name).is_file()]
    if missing:
        raise SystemExit('missing vendored files: ' + ', '.join(missing))
    # The transport must target this repository's existing ABI v2 (methods 1-16, 'FNC1' fence page).
    abi = (ROOT / 'drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoABI.h').read_text()
    if 'NativeAdrenoAbiVersion = 2' not in abi or 'NativeAdrenoAbiMaxQueues' not in abi:
        raise SystemExit('NativeAdrenoABI.h is not ABI v2')
    transport = (TREE / 'rust/backend-xnu-adreno/src/transport.rs').read_text()
    if 'FNC1' not in transport and 'FNC' not in transport:
        raise SystemExit('backend transport does not mention the FNC fence page')
    # The vendored A830 compiler needs Mesa 85fda3b3, not the Turnip pin used by the current bundle.
    mesa = re.search(r'(?m)^commit = "([0-9a-f]{40})"$', (ROOT / 'pins/native-metal.lock.toml').read_text().split('[mesa]')[1])
    if not mesa or mesa.group(1) != '85fda3b36405bcaea8bffc64aa4f2651dc90770d':
        raise SystemExit('unexpected NativeMetal Mesa pin')
    print(f"source: {TREE.relative_to(ROOT)} ({len(list(TREE.rglob('*')))} entries)")
    print(f"NativeMetal commit: {commit}")
    print('Mesa compiler pin: 85fda3b36405bcaea8bffc64aa4f2651dc90770d')
    if not (ROOT / 'tools/build-support/native-metal.py').is_file():
        raise SystemExit('build-support/native-metal.py is missing')
    print('build script: tools/build-support/native-metal.py (runs in the build container)')
    for tool in ('docker',):
        print(f"host tool {tool}: {'found' if shutil.which(tool) else 'MISSING (build-time)'}")


if __name__ == '__main__':
    main()
