#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""TurnipMetal's sources: the commit in pins/turnipmetal.lock.toml, or the directory TURNIPMETAL_DIR names (tools/build --turnipmetal).

  turnipmetal.py DIR     for a host test: put the pinned commit, from the git repository TURNIPMETAL names, into DIR and print where the sources are"""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import tomllib

PIN = tomllib.loads((Path(__file__).resolve().parents[2] / 'pins/turnipmetal.lock.toml').read_text())['source']
LOCAL = os.environ.get('TURNIPMETAL_DIR')
PATCHES = Path(__file__).resolve().parents[2] / 'drivers/soc/gpu/turnipmetal'


def overlay():
    return b''.join((PATCHES / name).read_bytes() for name in ('queues.patch', 'retirement.patch', 'desktop.patch'))


def prepare(directory, *, local=False):
    """Only edit build-owned copies. An explicit developer checkout must already provide the full series."""
    directory = Path(directory).resolve()
    patch = overlay()
    # A host-test archive can be nested inside a different git checkout.
    env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(directory.parent))
    command = ['git', '-C', directory, 'apply', '--whitespace=nowarn']
    if not subprocess.run(command + ['--reverse', '--check'], input=patch, env=env,
                          stderr=subprocess.DEVNULL).returncode:
        return directory
    if local:
        sys.exit(f'{directory}: --turnipmetal requires the experimental queues.patch, retirement.patch and desktop.patch already applied')
    subprocess.run(command, input=patch, env=env, check=True)
    return directory


def version():
    """What stands for the sources in the key of a product: the commit, or the content of a directory that may have changes."""
    if not LOCAL:
        return hashlib.sha256(PIN['commit'].encode() + overlay()).hexdigest()
    state = hashlib.sha256()
    names = subprocess.check_output(['git', '-C', LOCAL, 'ls-files', '-z', '--cached', '--others', '--exclude-standard'], text=True)
    for name in sorted(set(names.split('\0'))):
        if name and (file := Path(LOCAL) / name).is_file():
            state.update(name.encode() + b'\0' + hashlib.sha256(file.read_bytes()).digest())
    return state.hexdigest()


def unpack(directory):
    if LOCAL:
        return prepare(LOCAL, local=True)
    # A second extraction over the first would leave files created by the patches in place.
    directory = tempfile.mkdtemp(prefix='turnipmetal-', dir=directory)
    archive = subprocess.check_output(['git', '-C', os.environ['TURNIPMETAL'], 'archive', PIN['commit']])
    subprocess.run(['tar', '-x', '-C', directory], input=archive, check=True)
    return prepare(directory)


if __name__ == '__main__':
    print(unpack(sys.argv[1]))
