#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check, before `tools/build bundle` starts, everything the build would otherwise discover one step at a
time: host programs and libraries, Docker for a source build, KVM, disk space and the Apple inputs that only
the user can download. Every problem is listed at once."""
import ctypes
import ctypes.util
import hashlib
import os
from pathlib import Path
import platform
import runpy
import shutil
import socket
import subprocess
import sys
import tomllib
from urllib.parse import urlparse

REPO = Path(__file__).resolve().parents[2]
GIB = 1 << 30
# A complete layout output measured 71 GiB; a prebuilt output needs ~35 GiB; a rebuilt bundle about 23 GiB.
FRESH_OUTPUT_GIB = 75
PREBUILT_OUTPUT_GIB = 35
BUNDLE_OUTPUT_GIB = 25
# The pinned build container image takes about 3 GB, plus its build layers.
DOCKER_GIB = 8

# (program, Debian/Ubuntu package, what calls it on the host, required_in_prebuilt)
PROGRAMS = [
    ('git', 'git', 'pinned source checkouts', False),
    ('patch', 'patch', 'source patch series', False),
    ('dpkg-deb', 'dpkg', 'pinned Ubuntu packages', True),
    ('zstd', 'zstd', 'prebuilt release archives', True),
    ('tar', 'tar', 'source archives and the APFS helper VM', True),
    ('xz', 'xz-utils', 'source archives', False),
    ('cpio', 'cpio', 'the APFS helper VM', True),
    ('make', 'make', 'APFS tools and module', False),
    ('cc', 'gcc', 'APFS tools (mkapfs, apfsck)', False),
    # The pinned guest kernel headers (pins/image-tools.lock.toml) set CC = gcc-13 for the APFS module.
    ('gcc-13', 'gcc-13', 'APFS module for the pinned helper kernel', False),
    ('file', 'file', 'APFS helper VM', True),
    ('qemu-system-x86_64', 'qemu-system-x86', 'APFS helper VM', True),
    ('mformat', 'mtools', 'install bundle ESP image', True),
    ('mmd', 'mtools', 'install bundle ESP image', True),
    ('mcopy', 'mtools', 'install bundle ESP image', True),
]

# (program, where it comes from, what calls it on the host)
DARWIN_PROGRAMS = [
    ('git', 'Xcode Command Line Tools', 'pinned source checkouts'),
    ('patch', 'Xcode Command Line Tools', 'source patch series'),
    ('tar', 'macOS system', 'source archives and APFS volume staging'),
    ('cpio', 'macOS system', 'APFS helper VM initramfs'),
    ('file', 'macOS system', 'APFS helper VM binaries'),
    ('cc', 'Xcode Command Line Tools', 'native Mach-O trust-gate scanner'),
    ('hdiutil', 'macOS system', 'raw APFS image attachment'),
    ('newfs_apfs', 'macOS system', 'APFS volume formatting'),
    ('mount_apfs', 'macOS system', 'native APFS volume mounting'),
    ('fsck_apfs', 'macOS system', 'APFS volume verification'),
    ('diskutil', 'macOS system', 'APFS volume UUID verification'),
    ('make', 'Xcode Command Line Tools', 'mkapfs for the system disk'),
    ('qemu-system-aarch64', 'brew install qemu', 'APFS helper VM for the system disk (Hypervisor.framework)'),
    ('zstd', 'brew install zstd', 'prebuilt release archives'),
    ('mformat', 'brew install mtools', 'install bundle ESP image'),
    ('mmd', 'brew install mtools', 'install bundle ESP image'),
    ('mcopy', 'brew install mtools', 'install bundle ESP image'),
]
DOCKER_MIN_MEM_GIB = 14


def library(name):
    try:
        ctypes.CDLL(ctypes.util.find_library(name) or f'lib{name}.so.1')
        return True
    except OSError:
        return False


def free_gib(path):
    path = Path(path)
    while not path.exists():
        path = path.parent
    stat = os.statvfs(path)
    return stat.f_bavail * stat.f_frsize / GIB, path


def static_busybox():
    busybox = shutil.which('busybox')
    if busybox and shutil.which('file') and 'statically linked' in subprocess.run(['file', '-L', busybox], capture_output=True,
                                                          text=True).stdout:
        return busybox
    return None


def docker_problems(pin):
    if not shutil.which('docker'):
        return ['host: docker not found (every compiler of a source build runs in a pinned local container)']
    info = subprocess.run(['docker', 'info', '--format', '{{.DockerRootDir}}'], capture_output=True, text=True)
    if info.returncode:
        reason = (info.stderr.strip().splitlines() or ['no answer'])[-1]
        return [f'host: the Docker daemon is not usable by this user: {reason} '
                '(start it, or add the user to the docker group and log in again)']
    root = Path(info.stdout.strip().splitlines()[0]) if info.stdout.strip() else Path('/')
    image = subprocess.run(['docker', 'image', 'inspect', pin['container']['image']], capture_output=True).returncode == 0
    if not image and root.is_dir():
        space, where = free_gib(root)
        if space < DOCKER_GIB:
            return [f'disk: {where} (Docker) has {space:.0f} GiB free; the build image needs about {DOCKER_GIB} GiB']
    return []


def darwin_docker_problems(pin):
    if not shutil.which('docker'):
        return ['host: docker not found (source builds run every compiler in a pinned local container; '
                'prebuilt mode does not need Docker)']
    info = subprocess.run(['docker', 'info', '--format', '{{.DockerRootDir}}\n{{.NCPU}}\n{{.MemTotal}}'],
                          capture_output=True, text=True)
    if info.returncode:
        reason = (info.stderr.strip().splitlines() or ['no answer'])[-1]
        return [f'host: the Docker daemon is not usable by this user: {reason} '
                '(start Docker Desktop or OrbStack)']
    lines = info.stdout.strip().splitlines()
    root = Path(lines[0]) if lines else Path('/')
    vm_cpus = int(lines[1]) if len(lines) > 1 and lines[1].isdigit() else 0
    vm_mem = int(lines[2]) if len(lines) > 2 and lines[2].isdigit() else 0
    problems = []
    if vm_cpus and vm_cpus < 8:
        problems.append(f'host: Docker VM has {vm_cpus} CPUs; raise it to at least 8 CPUs in Docker Desktop / OrbStack settings')
    if vm_mem and vm_mem < DOCKER_MIN_MEM_GIB * GIB:
        problems.append(f'host: Docker VM has {vm_mem / GIB:.1f} GiB RAM; raise it to at least {DOCKER_MIN_MEM_GIB} GiB in Docker Desktop / OrbStack settings')
    image = subprocess.run(['docker', 'image', 'inspect', pin['container']['image']], capture_output=True).returncode == 0
    if not image and root.is_dir():
        space, where = free_gib(root)
        if space < DOCKER_GIB:
            problems.append(f'disk: {where} (Docker) has {space:.0f} GiB free; the build images need '
                            f'about {DOCKER_GIB} GiB')
    return problems


def apple_members(output, inputs, pin):
    """The pinned Apple members this build still has to download."""
    lock = tomllib.loads((REPO / 'pins/apple.lock.toml').read_text())
    components = runpy.run_path(str(REPO / 'tools/build-support/volumes.py'))['COMPONENTS']
    version = pin['desktop_collection']['build']
    wanted = [(version, pin['desktop_collection']['member'], output / 'driver-inputs/apple')]
    for member in lock['member']:
        if member['source'] == version and member['component'] in components:
            wanted.append((version, member.get('plain', member['file']), output / 'desktop/volumes/apple'))
    return [name for build, name, cache in wanted
            if not (inputs / 'apple' / build / name).is_file() and not (cache / build / name).is_file()]


def _git_has_commit(path, commit):
    path = Path(path)
    if not path.is_dir():
        return False
    return subprocess.run(['git', '-C', str(path), 'cat-file', '-e', commit + '^{commit}'],
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0


def _git_head_is(path, commit):
    path = Path(path)
    if not path.is_dir():
        return False
    try:
        return subprocess.check_output(['git', '-C', str(path), 'rev-parse', 'HEAD'],
                                       stderr=subprocess.DEVNULL, text=True).strip() == commit
    except (OSError, subprocess.CalledProcessError):
        return False


def _archive_matches(path, expected_sha256):
    path = Path(path)
    if not path.is_file():
        return False
    try:
        return hashlib.sha256(path.read_bytes()).hexdigest() == expected_sha256
    except OSError:
        return False


def source_cache_problems(output, inputs):
    """Sources a Mac host would fetch lazily from Git over HTTPS during the build.

    Detect missing caches before RAM installer/Desktop start and probe their hosts with a short timeout:
    an unreachable GitHub/GitLab otherwise only surfaces as a long hang or a late BUILD_RC=1."""
    output, inputs = Path(output), Path(inputs)
    missing = {}

    def need(name, url, commit, hint):
        key = (name, commit)
        if key not in missing:
            missing[key] = [url, commit, []]
        if hint not in missing[key][2]:
            missing[key][2].append(hint)

    kernel = tomllib.loads((REPO / 'pins/kernel-build.lock.toml').read_text())
    tools_lock = tomllib.loads((REPO / 'pins/image-tools.lock.toml').read_text())

    # RAM installer checkout (skipped when the output or product cache already holds installer.img).
    installer_ready = (output / 'ram-installer/installer.img').is_file() and (output / 'ram-installer/.installer-version').is_file()
    installer_cache = inputs / 'products/installer'
    installer_cached = installer_cache.is_dir() and any(installer_cache.iterdir())
    if not installer_ready and not installer_cached:
        linux = kernel['linux_boot']
        if not (_git_head_is(output / 'ram-installer/linux-src', linux['commit']) or
                _git_has_commit(inputs / 'git/linux-sm8750', linux['commit'])):
            need('linux-sm8750', linux['source'], linux['commit'],
                 'inputs/git/linux-sm8750 or output/ram-installer/linux-src')
        for name, pin in tools_lock.items():
            if name not in ('linux-apfs-rw', 'apfsprogs'):
                continue
            env_name = pin.get('archive_env', '')
            archives = ([Path(os.environ[env_name])] if env_name and os.environ.get(env_name) else [])
            archives.append(inputs / f'{name}-{pin["commit"][:8]}.tar.gz')
            archive_ok = any(_archive_matches(p, pin['archive_sha256']) for p in archives)
            cached_tree = output / 'ram-installer/tools' / f'{name}-{pin["commit"][:8]}' / '.pinned'
            if not archive_ok and not cached_tree.is_file():
                env_hint = f'{env_name} or ' if env_name else ''
                need(name, pin['git'], pin['commit'], f'{env_hint}inputs/{name}-{pin["commit"][:8]}.tar.gz')

    # Native mkapfs for Desktop volumes (the apfsprogs archive covers both targets).
    apfs = tools_lock['apfsprogs']
    apfs_env = os.environ.get(apfs.get('archive_env', ''))
    apfs_archives = ([Path(apfs_env)] if apfs_env else []) + [inputs / f'apfsprogs-{apfs["commit"][:8]}.tar.gz']
    apfs_archive_ok = any(_archive_matches(p, apfs['archive_sha256']) for p in apfs_archives)
    patch_digest = hashlib.sha256((REPO / 'image/patches/apfsprogs-darwin.patch').read_bytes()).hexdigest()[:12]
    mkapfs = output / f'desktop/volumes/tools/mkapfs-darwin-{patch_digest}-{apfs["commit"][:8]}'
    if not apfs_archive_ok and not (mkapfs.is_file() and os.access(mkapfs, os.X_OK)):
        need('apfsprogs', apfs['git'], apfs['commit'],
             f'APFSPROGS_ARCHIVE/inputs/apfsprogs-{apfs["commit"][:8]}.tar.gz or {mkapfs}')

    # Mesa source store for TurnipMetal.
    mesa = tomllib.loads((REPO / 'pins/mesa.lock.toml').read_text())['source']
    if not (_git_has_commit(output / 'metal-backend/store', mesa['commit']) or
            _git_has_commit(inputs / 'git/mesa', mesa['commit'])):
        need('mesa', mesa['url'], mesa['commit'], 'inputs/git/mesa or output/metal-backend/store')

    # UEFI firmware source trees unless the firmware products are already cached.
    firmware_cache = inputs / 'products/firmware'
    firmware_cached = any(firmware_cache.glob('*/.complete')) or (output / 'erhai-esp.fd').is_file()
    if not firmware_cached:
        fw = tomllib.loads((REPO / 'pins/firmware.lock.toml').read_text())
        for tree in fw['tree']:
            rel = tree['path']
            caches = [inputs / 'git/uefi' / rel, output / 'firmware-inputs/uefi' / rel]
            if not any(_git_has_commit(path, tree['commit']) for path in caches):
                need('uefi-sheng' if rel == '.' else f'uefi-sheng:{rel}', tree['url'], tree['commit'],
                     f'inputs/git/uefi/{rel}')
        for name, key, dest in (('UniXNU', 'unixnu', 'unixnu'), ('ext4', 'ext4', 'ext4')):
            pin = fw[key]
            caches = [inputs / 'git' / name, output / 'firmware-inputs' / dest]
            if not any(_git_has_commit(path, pin['commit']) for path in caches):
                need(name, pin['url'], pin['commit'], f'inputs/git/{name}')

    host_up = {}

    def host_reachable(url, timeout=3.0):
        parsed = urlparse(url)
        host = parsed.hostname
        if not host:
            return False
        port = parsed.port or (443 if parsed.scheme == 'https' else 80)
        key = (host, port)
        if key not in host_up:
            try:
                with socket.create_connection(key, timeout=timeout):
                    host_up[key] = True
            except OSError:
                host_up[key] = False
        return host_up[key]

    problems = []
    for (name, commit), (url, _, hints) in missing.items():
        if host_reachable(url):
            continue
        parsed = urlparse(url)
        host = parsed.hostname or url
        port = parsed.port or (443 if parsed.scheme == 'https' else 80)
        problems.append(f'source: {name} {commit[:12]} has no local cache ({", ".join(hints)}) and '
                        f'{host}:{port} is unreachable; preload the cache or restore network before building')
    return problems


def check(output, inputs, pin, digest, *, prebuilt=False):
    problems = []
    macos = sys.platform == 'darwin'
    if macos:
        if platform.machine() not in ('arm64', 'x86_64'):
            problems.append(f'host: macOS on Apple Silicon is required; this is {sys.platform} {platform.machine()}')
    elif sys.platform != 'linux' or platform.machine() != 'x86_64':
        problems.append(f'host: x86_64 Linux is required; this is {sys.platform} {platform.machine()}')
    if sys.version_info < (3, 12):
        problems.append(f'host: Python 3.12 or newer is required; this is {platform.python_version()}')

    absent = {}
    if macos:
        for name, source, use in DARWIN_PROGRAMS:
            if not shutil.which(name):
                absent.setdefault((source, use), []).append(name)
    else:
        for name, package, use, in_prebuilt in PROGRAMS:
            if prebuilt and not in_prebuilt:
                continue
            if not shutil.which(name):
                absent.setdefault((package, use), []).append(name)
    for (package, use), names in absent.items():
        source_hint = package if macos else f'Debian/Ubuntu package {package}'
        problems.append(f'host: {", ".join(names)} not found ({use}; {source_hint})')

    if macos:
        if not prebuilt:
            selected = subprocess.run(['/usr/bin/xcrun', '--find', 'clang'], capture_output=True)
            if selected.returncode:
                problems.append('host: install Xcode Command Line Tools with xcode-select --install '
                                '(APFS mkapfs and inventory scanner)')
        if os.geteuid() != 0 and not shutil.which('sudo'):
            problems.append('host: sudo not found (needed to preserve root:wheel ownership when staging APFS volumes)')
        if not (library('lzfse') or library('compression')):
            problems.append('host: neither liblzfse nor /usr/lib/libcompression.dylib is available '
                            '(decrypts AEA members)')
        tools_lock = tomllib.loads((REPO / 'pins/image-tools.lock.toml').read_text())
        release = tools_lock['guest-arm64']['release']
        kit = Path(os.environ.get('APFS_GUEST_KIT') or (inputs / f'apfs-guest-kit-{release}'))
        if not (kit / 'release').is_file() or (kit / 'release').read_text().strip() != release:
            problems.append(f'input: APFS guest kit {kit} for {release} is missing: build it with tools/apfs-guest-kit '
                            'on arm64 Linux or set APFS_GUEST_KIT')
    else:
        if shutil.which('tar') and 'GNU tar' not in subprocess.run(['tar', '--version'], capture_output=True,
                                                                   text=True).stdout:
            problems.append('host: tar is not GNU tar (the APFS helper VM copies it to keep owners and hard links)')
        busybox = static_busybox()
        if not busybox:
            problems.append('host: a statically linked busybox is needed (APFS helper VM; Debian/Ubuntu package '
                            'busybox-static)')
        if not prebuilt and shutil.which('cc') and subprocess.run(['cc', '-E', '-x', 'c', '-o', os.devnull, '-'],
                                                                  input='#include <stdlib.h>\n',
                                                                  capture_output=True, text=True).returncode:
            problems.append('host: the C compiler finds no C library headers (APFS tools; Debian/Ubuntu package '
                            'libc6-dev)')
        if not prebuilt and not library('elf'):
            problems.append('host: libelf.so.1 not found (objtool of the pinned helper kernel headers; '
                            'Debian/Ubuntu package libelf1t64 or libelf1)')
        if not library('lzfse'):
            problems.append('host: liblzfse not found (decompresses Apple\'s kernel collection for linking and decrypts '
                            'AEA members; Debian/Ubuntu package liblzfse1)')
        if not os.access('/dev/kvm', os.R_OK | os.W_OK):
            problems.append('host: /dev/kvm is missing or not readable and writable by this user (APFS helper VM; '
                            'enable virtualization and add the user to the kvm group)')

    downloads = apple_members(output, inputs, pin)
    if downloads:
        try:
            import cryptography  # noqa: F401  tools/fetch-inputs.py imports it before any Apple download
        except ImportError:
            pkg = 'pip install cryptography' if macos else 'Debian/Ubuntu package python3-cryptography'
            problems.append(f'host: Python package cryptography not found (downloads {len(downloads)} Apple '
                            f'members such as {downloads[0]}; {pkg})')

    if not prebuilt:
        sdk_tool = f'tools/apple-sdk --inputs {inputs} XCODE.xip'
        kernel_built = (output / 'builder/out/k27/kernel.macho').is_file()
        for key, xcode in (('mac_sdk', '26.1'), *([] if kernel_built else [('sdk', '26.5')])):
            entry = pin[key]
            settings = inputs / entry['directory'] / 'SDKSettings.json'
            if not settings.is_file():
                problems.append(f'input: {entry["directory"]} missing from {inputs}: download Xcode {xcode} '
                                f'({entry["url"]}, Apple Developer sign-in) and run {sdk_tool}')
            elif digest(settings) != entry['settings_sha256']:
                problems.append(f'input: {settings} is not the one of Xcode {xcode} (SHA-256 differs from '
                                'pins/kernel-build.lock.toml); move it away and run ' + sdk_tool)
        if not kernel_built:
            kdk = pin['kdk']
            path = inputs / kdk['filename']
            if not path.is_file():
                problems.append(f'input: {kdk["filename"]} missing from {inputs}: download {kdk["url"]} '
                                '(Apple Developer sign-in) and put the .dmg there unchanged')
            elif digest(path) != kdk['sha256']:
                problems.append(f'input: {path} differs from the pinned SHA-256 {kdk["sha256"]}; download it again')

    recipe = hashlib.sha256((REPO / 'tools/build-support/Dockerfile').read_bytes()).hexdigest()[:16]
    if not pin['container']['image'].endswith(':' + recipe):
        problems.append(f'project: pins/kernel-build.lock.toml [container] image must end in :{recipe}, '
                        'the start of the SHA-256 of tools/build-support/Dockerfile')
    if not prebuilt:
        problems += darwin_docker_problems(pin) if macos else docker_problems(pin)

    fresh_gib = PREBUILT_OUTPUT_GIB if prebuilt else FRESH_OUTPUT_GIB
    needed = BUNDLE_OUTPUT_GIB if (output / 'desktop/volumes/disk.img').is_file() else fresh_gib
    space, where = free_gib(output)
    if space < needed:
        problems.append(f'disk: {where} has {space:.0f} GiB free; this build needs about {needed} GiB')
    if macos and not prebuilt:
        problems += source_cache_problems(output, inputs)
    return problems
