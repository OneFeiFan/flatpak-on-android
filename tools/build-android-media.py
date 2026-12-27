#!/usr/bin/env python3
"""Build the Android media companion with the official Android SDK tools."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import zipfile


SOURCE = Path(__file__).resolve().parents[1] / 'media-android'


def run(*command):
    subprocess.run(command, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--platform', type=Path, required=True, help='Android SDK android.jar')
    parser.add_argument('--build-tools', type=Path, required=True)
    parser.add_argument('--keystore', type=Path, required=True)
    parser.add_argument('--key-alias', default='androiddebugkey')
    parser.add_argument('--store-password-env', default='FPC_ANDROID_STORE_PASSWORD')
    args = parser.parse_args()
    executable = '.exe' if os.name == 'nt' else ''
    tools = args.build_tools.resolve()
    platform = args.platform.resolve()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='fpc-media-') as staging:
        directory = Path(staging)
        classes = directory / 'classes'
        classes.mkdir()
        run('javac', '--release', '8', '-cp', platform, '-d', classes, *sorted(SOURCE.glob('*.java')))
        jar = directory / 'classes.jar'
        with zipfile.ZipFile(jar, 'w') as archive:
            for item in classes.rglob('*.class'):
                archive.write(item, item.relative_to(classes))
        run('java', '-cp', tools / 'lib/d8.jar', 'com.android.tools.r8.D8', '--lib', platform,
            '--min-api', '26', '--output', directory, jar)
        unsigned = directory / 'unsigned.apk'
        aligned = directory / 'aligned.apk'
        run(tools / f'aapt2{executable}', 'link', '-I', platform, '--manifest', SOURCE / 'AndroidManifest.xml',
            '-o', unsigned)
        with zipfile.ZipFile(unsigned, 'a', compression=zipfile.ZIP_DEFLATED) as archive:
            archive.write(directory / 'classes.dex', 'classes.dex')
        run(tools / f'zipalign{executable}', '-f', '4', unsigned, aligned)
        signer = tools / 'lib/apksigner.jar'
        run('java', '-jar', signer, 'sign', '--ks', args.keystore, '--ks-key-alias', args.key_alias,
            '--ks-pass', f'env:{args.store_password_env}', '--out', args.output, aligned)
        run('java', '-jar', signer, 'verify', args.output)


if __name__ == '__main__':
    main()
