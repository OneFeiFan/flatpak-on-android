#!/usr/bin/env python3
"""Package the verified Mesa Noble ARM64 release and its runtime dependencies."""

import argparse
from hashlib import sha256
from pathlib import Path
import json
import shutil
import subprocess
import tarfile
import tempfile


MESA_SHA256 = '6c456733fe9d3ef7a7a2d6c5519a42d55023f634842c16b48a8b9a817927f846'
ARM_LIB = 'usr/lib/aarch64-linux-gnu'
DRIVER_FILES = ('libEGL_mesa.so.0', 'libGLX_mesa.so.0', 'libgbm.so.1',
                'libgallium-27.0.0-devel.so', 'libvulkan_freedreno.so', 'dri/kgsl_dri.so')
DEPENDENCIES = ('libLLVM.so.20.1', 'libsensors.so.5', 'libedit.so.2', 'libxml2.so.2',
                'libicuuc.so.74', 'libicudata.so.74', 'libbsd.so.0', 'libmd.so.0')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--mesa', required=True, type=Path, help='the 27.0.0-devel-20261025-r2 Noble ARM64 archive')
    parser.add_argument('--probe', required=True, type=Path, help='the compiled ARM64 android-gpu-probe.c')
    parser.add_argument('packages', nargs='+', type=Path, help='runtime dependency ARM64 .deb packages')
    args = parser.parse_args()
    checksum = sha256()
    with args.mesa.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            checksum.update(block)
    if checksum.hexdigest() != MESA_SHA256:
        parser.error('Mesa archive does not match the verified Noble ARM64 release')
    with args.probe.open('rb') as stream:
        header = stream.read(20)
        if header[:6] != b'\x7fELF\x02\x01' or header[18:20] != b'\xb7\x00':
            parser.error('the graphics probe is not an AArch64 ELF executable')

    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='fpc-android-gpu-') as scratch:
        root = Path(scratch)
        bundle = root / 'bundle'
        library = bundle / 'lib'
        (library / 'dri').mkdir(parents=True)
        with tarfile.open(args.mesa) as mesa:
            for name in DRIVER_FILES:
                with mesa.extractfile(f'./{ARM_LIB}/{name}') as source, (library / name).open('wb') as dest:
                    shutil.copyfileobj(source, dest)
            manifests = {
                'egl.json': ('./usr/share/glvnd/egl_vendor.d/50_mesa.json', 'libEGL_mesa.so.0'),
                'vulkan.json': ('./usr/share/vulkan/icd.d/freedreno_icd.aarch64.json', 'libvulkan_freedreno.so'),
            }
            for name, (member, driver) in manifests.items():
                with mesa.extractfile(member) as source:
                    document = json.load(source)
                document['ICD']['library_path'] = f'/work/gpu/lib/{driver}'
                (bundle / name).write_text(json.dumps(document) + '\n', encoding='utf-8')
        deps = root / 'dependencies'
        deps.mkdir()
        for package in args.packages:
            architecture = subprocess.check_output(['dpkg-deb', '-f', package, 'Architecture'], text=True).strip()
            if architecture != 'arm64':
                parser.error(f'{package} is not an ARM64 package')
            subprocess.run(['dpkg-deb', '-x', package, deps], check=True)
        for name in DEPENDENCIES:
            paths = [deps / ARM_LIB / name, deps / 'lib/aarch64-linux-gnu' / name]
            source = next((path for path in paths if path.is_file()), None)
            if source is None or not source.resolve().is_relative_to(deps):
                parser.error(f'missing staged library {name}')
            shutil.copyfile(source, library / name)
        shutil.copyfile(args.probe, bundle / 'probe')
        with tarfile.open(args.output, 'w:gz', compresslevel=5) as archive:
            for source in sorted(bundle.rglob('*')):
                if source.is_file():
                    archive.add(source, arcname=source.relative_to(bundle).as_posix())


if __name__ == '__main__':
    main()
