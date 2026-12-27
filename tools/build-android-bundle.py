#!/usr/bin/env python3
"""Build an offline ARM64 Flatpak test session on a Debian/Ubuntu PC."""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import tempfile
import urllib.parse
import urllib.request
from pathlib import Path


PROJECT = Path(__file__).resolve().parents[1]
REGISTRY = 'https://registry-1.docker.io/v2/library/debian'
PIPEWIRE_VERSION = '1.6.11'
PIPEWIRE_SHA256 = 'f3f70c4af173cc93d05070a9d412efe3ef5889bdf4ac32298e2c0d9ae1350559'
PIPEWIRE_PREFIX = '/opt/fpc-pipewire'


def run(*argv, **kwargs):
    subprocess.run(argv, check=True, **kwargs)


def debian_root(root, scratch):
    query = urllib.parse.urlencode({'service': 'registry.docker.io', 'scope': 'repository:library/debian:pull'})
    with urllib.request.urlopen(f'https://auth.docker.io/token?{query}', timeout=35) as response:
        token = json.load(response)['token']
    headers = {
        'Authorization': f'Bearer {token}',
        'Accept': ', '.join((
            'application/vnd.oci.image.index.v1+json', 'application/vnd.oci.image.manifest.v1+json',
            'application/vnd.docker.distribution.manifest.list.v2+json',
            'application/vnd.docker.distribution.manifest.v2+json',
        )),
    }

    def get(path):
        return urllib.request.urlopen(urllib.request.Request(f'{REGISTRY}/{path}', headers=headers), timeout=35)

    with get('manifests/bookworm-slim') as response:
        manifest = json.load(response)
    digest = next(item['digest'] for item in manifest['manifests'] if
                  item['platform'].get('architecture') == 'arm64' and item['platform'].get('os') == 'linux')
    print(f'Debian bookworm-slim ARM64 manifest: {digest}', flush=True)
    with get(f'manifests/{digest}') as response:
        body = response.read()
    if f'sha256:{hashlib.sha256(body).hexdigest()}' != digest:
        raise RuntimeError('manifest digest mismatch')
    for layer in json.loads(body)['layers']:
        layer_digest = layer['digest']
        archive = scratch / 'debian-layer.tar.gz'
        with get(f'blobs/{layer_digest}') as response, archive.open('wb') as output:
            shutil.copyfileobj(response, output)
        with archive.open('rb') as payload:
            actual = hashlib.file_digest(payload, 'sha256') if hasattr(hashlib, 'file_digest') else hashlib.sha256(payload.read())
        if f'sha256:{actual.hexdigest()}' != layer_digest:
            raise RuntimeError('layer digest mismatch')
        run('tar', '-xzf', archive, '--no-same-owner', '-C', root)
    return digest


def debian_packages(root, scratch, packages, destination):
    apt = scratch / 'apt'
    lists = apt / 'lists'
    archives = apt / 'archives'
    for directory in (lists, archives):
        (directory / 'partial').mkdir(parents=True)
    sources = apt / 'sources.list'
    keyring = root / 'usr/share/keyrings/debian-archive-keyring.gpg'
    sources.write_text(f'deb [arch=arm64 signed-by={keyring}] https://deb.debian.org/debian bookworm main\n')
    config = apt / 'apt.conf'
    config.write_text(f'''Dir::Etc::parts "-";
Dir::Etc::main "/dev/null";
Dir::Etc::sourcelist "{sources}";
Dir::Etc::sourceparts "-";
Dir::Etc::preferences "/dev/null";
Dir::Etc::preferencesparts "-";
Dir::State "{apt}";
Dir::State::lists "{lists}";
Dir::State::status "{root / 'var/lib/dpkg/status'}";
Dir::Cache "{apt}";
Dir::Cache::archives "{archives}";
Dir::Log "{apt}";
APT::Architecture "arm64";
APT::Architectures {{ "arm64"; }};
Acquire::Languages "none";
Acquire::Retries "2";
Debug::NoLocking "true";
''')
    env = {**os.environ, 'APT_CONFIG': str(config)}
    run('apt-get', 'update', env=env)
    run('apt-get', 'install', '--download-only', '--no-install-recommends', '-y', *packages, env=env)
    for package in sorted(archives.glob('*.deb')):
        with subprocess.Popen(['dpkg-deb', '--fsys-tarfile', package], stdout=subprocess.PIPE) as contents:
            run('tar', '-x', '--keep-directory-symlink', '--no-same-owner', '-C', destination, stdin=contents.stdout)
            if contents.wait() != 0:
                raise RuntimeError(f'failed to extract {package.name}')


def arm64_toolchain(scratch, *, shared=False):
    cross = scratch / 'cross'
    cross.mkdir()
    packages = ('libc6-arm64-cross', 'libc6-dev-arm64-cross', 'linux-libc-dev-arm64-cross',
                'libgcc-11-dev-arm64-cross')
    if shared:
        packages += ('libgcc-s1-arm64-cross',)
    run('apt-get', 'download', *packages, cwd=cross)
    for package in sorted(cross.glob('*.deb')):
        run('dpkg-deb', '-x', package, cross)
    sysroot = cross / 'usr/aarch64-linux-gnu'
    gcc = cross / 'usr/lib/gcc-cross/aarch64-linux-gnu/11'
    target = ('clang', '--target=aarch64-linux-gnu', '--sysroot', sysroot, '-O2', '-Wall', '-Wextra', '-Werror')
    return target, sysroot / 'lib', gcc


def build_payload(staging, scratch, root, output):
    target, lib, gcc = arm64_toolchain(scratch)
    obj = scratch / 'guest-exec.o'
    run(*target, '-c', PROJECT / 'src/guest-exec.c', '-o', obj)
    run('ld.lld', '-static', '-o', staging / 'guest-exec', lib / 'crt1.o', lib / 'crti.o', gcc / 'crtbeginT.o', obj,
        '--start-group', lib / 'libc.a', gcc / 'libgcc.a', gcc / 'libgcc_eh.a', '--end-group', gcc / 'crtend.o',
        lib / 'crtn.o')
    run(*target, '-fuse-ld=lld', '-nostdlib', '-fPIC', '-shared', '-Wl,-z,defs',
        '-o', output / 'glycin-compat.so', PROJECT / 'src/glycin-compat.c', lib / 'libc.so.6')
    run(*target, '-fuse-ld=lld', '-nostdlib', '-fPIC', '-shared', '-Wl,-z,defs',
        '-o', output / 'qt-tmpfile-compat.so', PROJECT / 'src/qt-tmpfile-compat.c', lib / 'libc.so.6')
    runtime = staging / 'runtime'
    (runtime / 'usr/lib/aarch64-linux-gnu').mkdir(parents=True)
    (runtime / 'usr/etc').mkdir()
    for name in ('ld-linux-aarch64.so.1', 'libc.so.6'):
        shutil.copy2(root / 'usr/lib/aarch64-linux-gnu' / name, runtime / 'usr/lib/aarch64-linux-gnu' / name)
    (runtime / 'usr/lib/ld-linux-aarch64.so.1').symlink_to('aarch64-linux-gnu/ld-linux-aarch64.so.1')
    run(*target, '-fuse-ld=lld', '-nostdlib', '-no-pie', '-Wl,-e,_start',
        '-Wl,--dynamic-linker=/lib/ld-linux-aarch64.so.1', '-DFLATPAK_FIXTURE',
        '-o', staging / 'probe', PROJECT / 'tests/android-glibc-probe.c', lib / 'libc.so.6')


def build_screencast(staging, scratch):
    if any(shutil.which(tool) is None for tool in ('meson', 'ninja', 'pkg-config')):
        raise RuntimeError('The screencast overlay requires Meson, Ninja, and pkg-config')
    archive = scratch / 'pipewire.tar.gz'
    url = f'https://codeload.github.com/PipeWire/pipewire/tar.gz/refs/tags/{PIPEWIRE_VERSION}'
    with urllib.request.urlopen(url, timeout=60) as response, archive.open('wb') as output:
        shutil.copyfileobj(response, output)
    if hashlib.sha256(archive.read_bytes()).hexdigest() != PIPEWIRE_SHA256:
        raise RuntimeError('PipeWire source archive checksum mismatch')
    run('tar', '-xzf', archive, '-C', scratch)

    target, libc, gcc = arm64_toolchain(scratch, shared=True)
    sysroot = libc.parents[2]
    empty_pkgconfig = scratch / 'empty-pkgconfig'
    empty_pkgconfig.mkdir()
    machine = scratch / 'aarch64.ini'
    compiler = ['clang', '--target=aarch64-linux-gnu', f'--sysroot={sysroot}']
    c_args = ['-isystem', str(libc.parent / 'include'), '-mno-outline-atomics']
    link_args = [f'-B{gcc}', f'-B{libc}', f'-L{gcc}', f'-L{libc}', '-fuse-ld=lld']
    machine.write_text(f"""[binaries]
c = {compiler!r}
ar = 'ar'
pkg-config = {shutil.which('pkg-config')!r}

[built-in options]
c_args = {c_args!r}
c_link_args = {link_args!r}

[properties]
pkg_config_libdir = {str(empty_pkgconfig)!r}

[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
""", encoding='utf-8')
    build = scratch / 'pipewire-build'
    run('meson', 'setup', build, scratch / f'pipewire-{PIPEWIRE_VERSION}',
        '--cross-file', machine, '--prefix', PIPEWIRE_PREFIX, '--libdir', 'lib',
        '--buildtype', 'release', '--wrap-mode', 'nodownload',
        '-Dauto_features=disabled', '-Dexamples=disabled', '-Dtests=disabled',
        '-Dpipewire-jack=disabled', '-Dpipewire-v4l2=disabled', '-Dsession-managers=[]',
        '-Dspa-plugins=enabled', '-Ddbus=disabled', '-Dflatpak=disabled')
    run('ninja', '-C', build, '-j', '8')
    run('meson', 'install', '-C', build, '--no-rebuild',
        env={**os.environ, 'DESTDIR': str(staging)})

    private = staging / PIPEWIRE_PREFIX.lstrip('/')
    headers = staging / 'usr/include'
    libraries = staging / 'usr/lib/aarch64-linux-gnu'
    obj = scratch / 'linux-x11-stream.o'
    run(*target, '-std=gnu11', '-isystem', headers,
        '-isystem', private / 'include/pipewire-0.3', '-isystem', private / 'include/spa-0.2',
        '-c', PROJECT / 'src/linux-x11-stream.c', '-o', obj)
    run('ld.lld', '--dynamic-linker=/lib/ld-linux-aarch64.so.1', '--allow-shlib-undefined',
        '-o', private / 'bin/fpc-x11-stream', libc / 'crt1.o', libc / 'crti.o', gcc / 'crtbegin.o', obj,
        private / 'lib/libpipewire-0.3.so.0', libraries / 'libX11.so.6', libraries / 'libXfixes.so.3',
        libraries / 'libXcomposite.so.1',
        libc / 'libc.so.6', gcc / 'crtend.o', libc / 'crtn.o')
    (private / 'share/window-screencast').touch()
    (private / 'share/camera-frames').touch()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--with-python-probes', action='store_true',
                        help='Include Python test dependencies for legacy diagnostics only')
    overlays = parser.add_mutually_exclusive_group()
    overlays.add_argument('--file-portal-overlay', action='store_true',
                          help='Package native desktop and portal libraries for an existing Debian session')
    overlays.add_argument('--desktop-overlay', action='store_true',
                          help='Package Openbox, LXTerminal, Dunst, and PermissionStore for a shared desktop')
    overlays.add_argument('--portal-tools-overlay', action='store_true',
                          help='Package the Linux file manager and GTK portal backend')
    overlays.add_argument('--screencast-overlay', action='store_true',
                          help='Package a private PipeWire service and X11 screen capture')
    overlays.add_argument('--benchmark-tools', action='store_true',
                          help='Build the static Android ARM64 clock and I/O probe')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='flatpak-arm64-') as directory:
        scratch = Path(directory)
        if args.benchmark_tools:
            target, _, _ = arm64_toolchain(scratch)
            obj = scratch / 'android-io-probe.o'
            run(*target, '-ffreestanding', '-c', PROJECT / 'tests/android-io-probe.c', '-o', obj)
            run('ld.lld', '-static', '-o', args.output / 'android-io-probe', obj)
            return
        root = scratch / 'root'
        staging = scratch / 'kit'
        root.mkdir()
        staging.mkdir()
        manifest = debian_root(root, scratch)
        if args.file_portal_overlay or args.desktop_overlay or args.portal_tools_overlay or args.screencast_overlay:
            if args.desktop_overlay:
                packages = ('openbox', 'lxterminal', 'dunst', 'xdg-desktop-portal')
                archive = 'android-desktop.tar.gz'
            elif args.portal_tools_overlay:
                packages = ('pcmanfm', 'xdg-desktop-portal-gtk')
                archive = 'android-portal-tools.tar.gz'
            elif args.screencast_overlay:
                packages = ('libx11-dev', 'libxfixes-dev', 'libxcomposite-dev', 'libgcc-s1')
                archive = 'android-screencast.tar.gz'
            else:
                packages = ('libgtk-3-0', 'gsettings-desktop-schemas', 'libglib2.0-bin', 'libgdk-pixbuf2.0-bin', 'libxss1',
                            'libxtst6', 'libarchive13', 'libxml2', 'libjson-c5', 'libstdc++6')
                if args.with_python_probes:
                    packages += ('gir1.2-gtk-3.0', 'python3-gi')
                archive = 'android-file-portal.tar.gz'
            debian_packages(root, scratch, packages, staging)
            if args.screencast_overlay:
                build_screencast(staging, scratch)
            run('tar', '-czf', args.output / archive,
                '--hard-dereference', '-C', staging, '.')
            return
        packages = ('flatpak', 'ca-certificates', 'libstdc++6', 'libjson-c5')
        if args.with_python_probes:
            packages += ('python3',)
        debian_packages(root, scratch, packages, root)
        # Package extraction does not run update-ca-certificates.
        certificates = sorted((root / 'usr/share/ca-certificates/mozilla').glob('*.crt'))
        if not certificates:
            raise RuntimeError('Debian ca-certificates did not provide Mozilla roots')
        trust_store = root / 'etc/ssl/certs/ca-certificates.crt'
        trust_store.parent.mkdir(parents=True, exist_ok=True)
        trust_store.write_bytes(b'\n'.join(cert.read_bytes() for cert in certificates))
        build_payload(staging, scratch, root, args.output)
        (staging / 'debian-manifest.txt').write_text(manifest + '\n')
        root.rename(staging / 'session')
        run('tar', '-czf', args.output / 'android-session.tar.gz', '--hard-dereference', '-C', staging, '.')


if __name__ == '__main__':
    main()
