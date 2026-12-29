#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build, sign and stage the read-only keyboard diagnostic utility."""
import os
from pathlib import Path
import subprocess
import sys


def build(work):
    source = Path(__file__).resolve().parent
    obj = work / 'erhai-osk.o'
    root = work / 'install'
    target = root / 'usr/local/libexec/erhai-osk'
    target.parent.mkdir(parents=True, exist_ok=True)
    sdk, cc, ld, signer = (os.environ[k] for k in ('SDK', 'CC', 'LD', 'SIGNER'))
    subprocess.run([cc, '-target', 'arm64e-apple-macos14.0', '-isysroot', sdk,
                    '-Wall', '-Wextra', '-Werror', '-O2', '-fobjc-arc', '-fblocks',
                    '-I', source.parents[1] / 'drivers/common/include',
                    '-c', source / 'erhai-osk.m', '-o', obj], check=True)
    subprocess.run([ld, '-arch', 'arm64e', '-platform_version', 'macos', '14.0', '26.1',
                    '-syslibroot', sdk, '-o', target, obj,
                    '-framework', 'Foundation', '-framework', 'CoreFoundation',
                    '-framework', 'IOKit', '-lobjc', '-lSystem'], check=True)
    subprocess.run([signer, 'sign', '--config-file', '/dev/null', '--binary-identifier',
                    'org.erhai.osk', target], check=True)
    target.chmod(0o755)


if __name__ == '__main__':
    build(Path(sys.argv[1]))
