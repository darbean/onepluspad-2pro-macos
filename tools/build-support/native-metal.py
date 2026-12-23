#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the BapiGso NativeMetal A830 bundle executable for arm64e macOS.

The tree under userland/nativemetal (UniXNU/NativeMetal PR #93) is compiled directly: AIR -> NIR -> IR3
against the pinned Mesa 85fda3b3 compiler static archives, the Rust native-metal-v2-ffi runtime, the
A8XX-capable pm4-a740 emitter and the NativeAdrenoMetalV2 Object-C++ plugin, linked as one MH_BUNDLE.
No Vulkan, metal2vulkan, Turnip or LLVM runtime is linked.
"""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tomllib

PROJECT = Path('/project')
BUILD = Path('/build/native-metal')
SDK = Path(os.environ.get('MACOS_SDK', '/macos-sdk'))
LLVM = Path('/usr/lib/llvm-21/bin')
LINKER = '/opt/apple-toolchain/bin/aarch64-apple-darwin-ld'
NATIVE = PROJECT / 'userland/nativemetal'

PM4_SOURCES = (
    'src/ib_writer.cpp',
    'src/emitter.cpp',
    'src/sysmem_3d.cpp',
    'src/gmem_a740.cpp',
    'src/ubwc_a740.cpp',
    'src/descriptors_a740.cpp',
)
AIR_SOURCES = (
    'mtlb_parser.cpp',
    'bitcode_reader.cpp',
    'air_metadata.cpp',
    'air_to_nir.cpp',
    'ir3_pipeline.cpp',
    'air_to_nir_cabi.cpp',
    'air_cache.cpp',
)
MESA_TARGETS = (
    'src/freedreno/ir3/libfreedreno_ir3.a',
    'src/freedreno/isa/libir3encode.a',
    'src/freedreno/isa/libir3decode.a',
    'src/freedreno/common/libfreedreno_common.a',
    'src/compiler/nir/libnir.a',
    'src/compiler/isaspec/libisaspec.a',
    'src/compiler/libcompiler.a',
    'src/util/libmesa_util.a',
    'src/c11/impl/libmesa_util_c11.a',
    'src/util/libmesa_util_simd.a',
    'src/util/blake3/libblake3.a',
)
MESA_LIBS = (
    'src/freedreno/ir3/libfreedreno_ir3.a',
    'src/freedreno/isa/libir3encode.a',
    'src/freedreno/isa/libir3decode.a',
    'src/freedreno/common/libfreedreno_common.a',
    'src/compiler/nir/libnir.a',
    'src/compiler/isaspec/libisaspec.a',
    'src/compiler/libcompiler.a',
    'src/util/libmesa_util.a',
    'src/c11/impl/libmesa_util_c11.a',
    'src/util/libmesa_util_simd.a',
    'src/util/blake3/libblake3.a',
)
IOGPU_TBD = '''--- !tapi-tbd
tbd-version:     4
targets:         [ arm64e-macos ]
install-name:    '/System/Library/PrivateFrameworks/IOGPU.framework/Versions/A/IOGPU'
current-version: 162.11
exports:
  - targets:         [ arm64e-macos ]
    objc-classes:    [ IOGPUMetalDevice ]
...
'''


def run(*args, **kwargs):
    subprocess.run([str(a) for a in args], check=True, **kwargs)


def write_arm64e_target_spec(rust, dest, env=None):
    raw = subprocess.check_output(
        ['rustc', '+' + rust, '-Z', 'unstable-options', '--print', 'target-spec-json',
         '--target', 'aarch64-apple-darwin'], text=True, env=env)
    spec = json.loads(raw)
    spec.pop('is-builtin', None)
    spec['llvm-target'] = 'arm64e-apple-macosx'
    spec['abi'] = 'pauthtest'
    spec['llvm-abiname'] = 'pauthtest'
    spec['metadata'] = {
        'description': 'ARM64e Apple Darwin with clang arm64e pointer authentication',
        'host_tools': True, 'std': True, 'tier': 3,
    }
    dest.write_text(json.dumps(spec, indent=2) + '\n')
    return dest


def prepare_cargo_home(cargo_home):
    cargo_ro = Path('/cargo-ro')
    if not cargo_ro.is_dir():
        return
    cargo_home.mkdir(parents=True, exist_ok=True)
    for name in ('bin', 'registry'):
        src = cargo_ro / name
        dst = cargo_home / name
        if not src.exists():
            continue
        if dst.is_symlink():
            if os.readlink(dst) == str(src):
                continue
            dst.unlink()
        elif dst.is_dir():
            shutil.rmtree(dst)
        dst.symlink_to(src)


def write_mesa_cross(dest):
    def meson_list(values):
        return '[' + ', '.join("'" + v.replace("'", "\\'") + "'" for v in values) + ']'
    cflags = ['-target', 'arm64e-apple-macos14.0', '-isysroot', str(SDK), '-fstack-protector-strong']
    ldflags = [*cflags, '--ld-path=' + LINKER]
    lines = [
        '[binaries]',
        "c = ['/usr/bin/ccache', '/usr/lib/llvm-21/bin/clang']",
        "cpp = ['/usr/bin/ccache', '/usr/lib/llvm-21/bin/clang++']",
        "objc = ['/usr/bin/ccache', '/usr/lib/llvm-21/bin/clang']",
        "ar = '" + str(LLVM / 'llvm-ar') + "'",
        "strip = '" + str(LLVM / 'llvm-strip') + "'",
        "pkg-config = '/usr/bin/false'",
        '[host_machine]',
        "system = 'darwin'",
        "cpu_family = 'aarch64'",
        "cpu = 'arm64'",
        "endian = 'little'",
        '[properties]',
        'needs_exe_wrapper = true',
        '[built-in options]',
        'c_args = ' + meson_list(cflags),
        'c_link_args = ' + meson_list(ldflags),
        'cpp_args = ' + meson_list(cflags),
        'cpp_link_args = ' + meson_list(ldflags),
        '',
    ]
    dest.write_text('\n'.join(lines))


def build_mesa(pin, jobs):
    source = BUILD / 'mesa'
    meson_build = BUILD / 'mesa-build'
    cross = BUILD / 'cross-arm64e.txt'
    stamp = meson_build / '.native-metal-pin'
    write_mesa_cross(cross)
    overlay = PROJECT / 'tools/native-metal/ir3-spill-oom.patch'
    key = pin['commit'] + '\n' + hashlib.sha256(overlay.read_bytes()).hexdigest() + '\n' + cross.read_text()
    if meson_build.exists() and (not stamp.is_file() or stamp.read_text() != key):
        shutil.rmtree(meson_build)
    compile_mesa(source, meson_build, jobs, '--cross-file', str(cross))
    stamp.write_text(key)
    return meson_build


def compile_mesa(source, meson_build, jobs, *options):
    if not (meson_build / 'build.ninja').is_file():
        run('meson', 'setup', str(meson_build), str(source), *options,
            '--wrap-mode=nodownload',
            '-Dbuildtype=release', '-Dgallium-drivers=', '-Dvulkan-drivers=freedreno',
            '-Dfreedreno-kmds=', '-Dplatforms=', '-Dglx=disabled', '-Degl=disabled', '-Dgbm=disabled',
            '-Dopengl=false', '-Dgles1=disabled', '-Dgles2=disabled', '-Dllvm=disabled',
            '-Dshared-glapi=disabled', '-Dxmlconfig=disabled', '-Dshader-cache=enabled', '-Dtools=',
            '-Dbuild-tests=false', '-Dvideo-codecs=', '-Dvulkan-layers=', '-Dlibunwind=disabled',
            '-Dlmsensors=disabled', '-Dvalgrind=disabled', '-Dexpat=disabled', '-Dzstd=disabled',
            '-Db_ndebug=true')
    run('ninja', '-C', str(meson_build), '-j' + jobs, *MESA_TARGETS)
    for lib in MESA_LIBS:
        if not (meson_build / lib).is_file():
            raise SystemExit(f'Mesa compiler archive missing: {lib}')


def build_rust(rust, jobs):
    cargo_home = BUILD / 'cargo'
    prepare_cargo_home(cargo_home)
    rustup_home = Path('/rustup') if Path('/rustup').is_dir() else (BUILD / 'rustup')
    env = dict(os.environ, CARGO_HOME=str(cargo_home), RUSTUP_HOME=str(rustup_home),
               CARGO_BUILD_JOBS=jobs,
               RUSTFLAGS='-Zpointer-authentication=-init-fini',
               MACOSX_DEPLOYMENT_TARGET='14.0', SDKROOT=str(SDK))
    env['PATH'] = str(cargo_home / 'bin') + ':' + env.get('PATH', '')
    if not (cargo_home / 'bin/rustup').is_file():
        run('/usr/local/bin/rustup-init', '-y', '--no-modify-path', '--profile', 'minimal',
            '--default-toolchain', rust, '--component', 'rust-src', env=env)
    run('rustup', 'component', 'list', '--toolchain', rust, '--installed', env=env)
    target_dir = BUILD / 'rust-target'
    spec = write_arm64e_target_spec(rust, BUILD / 'arm64e-apple-darwin.json', env=env)
    run('cargo', '+' + rust, 'build', '--release', '--locked', '-Zbuild-std=std,panic_unwind',
        '-Zjson-target-spec', '--manifest-path', str(NATIVE / 'Cargo.toml'),
        '-p', 'native-metal-v2-ffi', '--target', str(spec), '--target-dir', str(target_dir), env=env)
    lib = target_dir / 'arm64e-apple-darwin/release/libnative_metal_v2_ffi.a'
    if not lib.is_file():
        raise SystemExit(f'Rust static library missing: {lib}')
    return lib


def air_command(air, mesa_src, mesa_build, *target):
    air_flags = [
        str(LLVM / 'clang++'), *target,
        '-std=c++20', '-O2', '-g', '-fstack-protector-strong', '-Wall', '-Wextra', '-Werror',
        '-DNM_AIR_HAS_MESA=1', '-DNDEBUG', '-DUTIL_ARCH_LITTLE_ENDIAN=1', '-DUTIL_ARCH_BIG_ENDIAN=0',
        '-DHAVE_PTHREAD=1', '-DHAVE_TIMESPEC_GET=1', '-DHAVE_STRUCT_TIMESPEC=1',
        f'-I{air / "include"}', f'-I{air / "src"}',
    ]
    for sub in (mesa_src / 'include', mesa_src / 'src', mesa_src / 'src/compiler',
                mesa_src / 'src/compiler/nir', mesa_src / 'src/freedreno',
                mesa_src / 'src/freedreno/common', mesa_src / 'src/freedreno/ir3',
                mesa_build / 'src', mesa_build / 'src/compiler', mesa_build / 'src/compiler/nir',
                mesa_build / 'src/freedreno/ir3', mesa_build / 'src/freedreno/isa'):
        air_flags += ['-isystem', str(sub)]
    return air_flags


def seed_air(source, library, destination):
    """Compile a Linux host worker using the same patched Mesa and AIR units as the arm64e plug-in."""
    air = NATIVE / 'cpp/air-to-nir'
    host = source.parent / 'host'
    compile_mesa(source, host, os.environ['JOBS'])
    worker = host / 'nm_air_precompile'
    run(*air_command(air, source, host, '-DHAVE_FUNC_ATTRIBUTE_PACKED=1'),
        '-I', NATIVE / 'schema/include', *(air / 'src' / name for name in AIR_SOURCES),
        air / 'tools/nm_air_precompile.cpp', '-Wl,--start-group', *(host / lib for lib in MESA_LIBS),
        '-Wl,--end-group', '-pthread', '-lz', '-ldl', '-o', worker)
    destination.mkdir(parents=True)
    run(worker, library, '--cache-dir', destination, '--chip', 'a830', '--fs-desc-set-1')


def compile_cpp(sdk):
    obj = BUILD / 'obj'
    shutil.rmtree(obj, ignore_errors=True)
    obj.mkdir(parents=True)
    pm4 = NATIVE / 'cpp/pm4-a740'
    air = NATIVE / 'cpp/air-to-nir'
    mesa_src = BUILD / 'mesa'
    mesa_build = BUILD / 'mesa-build'
    pm4_flags = [
        str(LLVM / 'clang++'), '-target', 'arm64e-apple-macos14.0', '-isysroot', str(sdk),
        '-std=c++20', '-O2', '-g', '-fstack-protector-strong', '-Wall', '-Wextra',
        '-DNM_PM4_ENABLE_A8XX=1',
        f'-I{NATIVE / "schema/include"}', f'-I{pm4 / "include"}',
        f'-I{pm4 / "third_party/mesa-registers/generated"}',
    ]
    air_flags = air_command(air, mesa_src, mesa_build, '-target', 'arm64e-apple-macos14.0', '-isysroot', str(sdk))
    objc_flags = [
        str(LLVM / 'clang++'), '-target', 'arm64e-apple-macos14.0', '-isysroot', str(sdk),
        '-std=c++20', '-O2', '-g', '-fstack-protector-strong', '-fobjc-arc',
        '-DNM_PM4_ENABLE_A8XX=1',
        f'-I{NATIVE / "schema/include"}', f'-I{pm4 / "include"}',
        f'-I{pm4 / "third_party/mesa-registers/generated"}',
        f'-I{NATIVE / "objc/NativeAdrenoMetalV2"}', f'-I{air / "include"}',
    ]
    units = []
    for name in PM4_SOURCES:
        units.append((pm4 / name, obj / (Path(name).stem + '.o'), pm4_flags))
    for name in AIR_SOURCES:
        units.append((air / 'src' / name, obj / ('air_' + Path(name).stem + '.o'), air_flags))
    units.append((NATIVE / 'objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm',
                  obj / 'NativeAdrenoMetalV2.o', objc_flags))

    def compile_one(unit):
        src, dest, flags = unit
        run(*flags, '-c', src, '-o', dest)
    jobs = max(1, int(os.environ.get('JOBS', '8')))
    with ThreadPoolExecutor(max_workers=min(jobs, len(units))) as pool:
        list(pool.map(compile_one, units))
    return [dest for _, dest, _ in units]


def link_bundle(objects, rust_lib, mesa_build):
    frameworks = BUILD / 'frameworks'
    iogpu = frameworks / 'IOGPU.framework'
    iogpu.mkdir(parents=True, exist_ok=True)
    (iogpu / 'IOGPU.tbd').write_text(IOGPU_TBD)
    output = BUILD / 'NativeAdrenoMetal'
    tmp = BUILD / 'NativeAdrenoMetal.tmp'
    tmp.unlink(missing_ok=True)
    run(LLVM / 'clang++', '-target', 'arm64e-apple-macos14.0', '-isysroot', str(SDK),
        '--ld-path=' + LINKER, '-bundle', '-Wl,-dead_strip', '-Wl,-S', f'-F{frameworks}',
        '-o', tmp, *objects, rust_lib, *(mesa_build / lib for lib in MESA_LIBS),
        '-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOSurface',
        '-framework', 'IOKit', '-framework', 'CoreFoundation', '-framework', 'IOGPU',
        '-lobjc', '-lc++', '-lSystem', '-liconv', '-lz')
    tmp.replace(output)
    return output


def main():
    BUILD.mkdir(parents=True, exist_ok=True)
    pin = tomllib.loads((PROJECT / 'pins/native-metal.lock.toml').read_text())
    rust = tomllib.loads((PROJECT / 'pins/metal2vulkan.lock.toml').read_text())['rust']['toolchain']
    jobs = max(1, int(os.environ.get('JOBS', '8')))
    mesa_build = build_mesa(pin['mesa'], str(jobs))
    rust_lib = build_rust(rust, str(jobs))
    objects = compile_cpp(SDK)
    output = link_bundle(objects, rust_lib, mesa_build)
    print(output)


if __name__ == '__main__':
    main()
