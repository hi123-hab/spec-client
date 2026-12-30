#!/usr/bin/env python3
"""Bundle the checked Linux x86_64 build and non-glibc shared dependencies."""

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile


BASE_LIBRARIES = re.compile(r'^(?:lib(?:c|m|mvec|dl|pthread|rt|resolv|util|anl)\.so(?:\.|$)|ld-linux)')


def digest(path):
    with path.open('rb') as file:
        return sha256(file.read()).hexdigest()


def dependencies(binary):
    text = subprocess.check_output(['ldd', binary], text=True)
    if 'not found' in text:
        raise RuntimeError('Unresolved ELF dependencies:\n' + text)
    result = {}
    for row in text.splitlines():
        match = re.match(r'\s*(\S+) => (/.*?) \(0x[0-9a-f]+\)', row)
        if match:
            name, path = match.groups()
        else:
            match = re.match(r'\s*(/.*?) \(0x[0-9a-f]+\)', row)
            if not match:
                continue
            path = match.group(1)
            name = Path(path).name
        if not BASE_LIBRARIES.match(name):
            result[name] = Path(path)
    return result


def required_glibc(paths):
    versions = set()
    for path in paths:
        text = subprocess.check_output(['readelf', '--version-info', path], text=True)
        versions.update(tuple(map(int, value.split('.'))) for value in re.findall(r'GLIBC_(\d+\.\d+(?:\.\d+)?)', text))
    return '.'.join(map(str, max(versions))) if versions else 'unknown'


def package(root, build, output):
    binary = build / 'DDNet'
    header = subprocess.check_output(['readelf', '-h', binary], text=True)
    if 'Advanced Micro Devices X86-64' not in header:
        raise RuntimeError('Expected a Linux x86_64 ELF executable')
    if output.exists() or output.with_suffix('.xz.sha256').exists():
        raise FileExistsError(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    libraries = dependencies(binary)
    with tempfile.TemporaryDirectory(prefix='spec-linux-package-', dir=build) as temp:
        stage = Path(temp) / 'spec-client-4.0-linux-x86_64'
        (stage / 'lib').mkdir(parents=True)
        copied = stage / 'DDNet'
        shutil.copy2(binary, copied)
        subprocess.run(['strip', '--strip-unneeded', copied], check=True)
        needed = subprocess.check_output(['patchelf', '--print-needed', copied], text=True).splitlines()
        for name in needed:
            if '/' in name:
                subprocess.run(['patchelf', '--replace-needed', name, Path(name).name, copied], check=True)
        subprocess.run(['patchelf', '--set-rpath', '$ORIGIN/lib', copied], check=True)
        for name, path in libraries.items():
            destination = stage / 'lib' / Path(name).name
            shutil.copy2(path.resolve(), destination)
            subprocess.run(['patchelf', '--set-rpath', '$ORIGIN', destination], check=True)
        minimum = required_glibc([copied, *(stage / 'lib').iterdir()])
        env = dict(os.environ, LD_LIBRARY_PATH=str(stage / 'lib'))
        check = subprocess.check_output(['ldd', copied], text=True, env=env)
        if 'not found' in check:
            raise RuntimeError(check)
        for name in libraries:
            if Path(name).name not in check:
                raise RuntimeError('Bundled dependency was not resolved: ' + name)
        shutil.copytree(build / 'data', stage / 'data', ignore=shutil.ignore_patterns('kinetix_icon.png'))
        for name in ['spec_client_icon.png', 'languages/russian.txt']:
            if digest(stage / 'data' / name) != digest(root / 'data' / name):
                raise RuntimeError('Outdated release asset: ' + name)
        (stage / 'user').mkdir()
        (stage / 'user/settings_ddnet.cfg').write_text(
            'cl_languagefile "languages/russian.txt"\ncl_show_welcome 0\n'
            'kx_ui_settings_on 1\nbind insert "toggle cl_clickgui 1 0"\n', encoding='utf-8')
        (stage / 'storage.cfg').write_text('add_path user\nadd_path $DATADIR\nadd_path $CURRENTDIR\n')
        launcher = stage / 'spec-client'
        launcher.write_text('#!/bin/sh\nset -eu\ncd -- "$(dirname -- "$0")"\n'
                            'export LD_LIBRARY_PATH="$PWD/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"\n'
                            'exec "$PWD/DDNet" "$@"\n')
        launcher.chmod(0o755)
        (stage / 'README-RU.txt').write_text(
            'spec client 4.0 — Linux x86_64\n\n'
            'Распакуй весь архив, затем запусти ./spec-client.\n'
            'Insert — меню функций; русский включён сразу.\n'
            'Переносной профиль хранится в папке user; существующий DDNet не меняется.\n\n'
            f'Требуется glibc {minimum} или новее и драйвер OpenGL/Vulkan.\n'
            'Остальные связанные библиотеки находятся в lib.\n'
            'Для старых дистрибутивов пересобери исходники по docs/BUILDING.md.\n', encoding='utf-8')
        for name in ['LICENSE', 'license.txt']:
            shutil.copy2(root / name, stage / name)
        licenses = stage / 'library-licenses'
        owners = set()
        if shutil.which('pacman'):
            for path in libraries.values():
                result = subprocess.run(['pacman', '-Qqo', path.resolve()], text=True, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
                if result.returncode == 0:
                    owners.update(result.stdout.splitlines())
            for owner in sorted(owners):
                source = Path('/usr/share/licenses') / owner
                if source.is_dir():
                    shutil.copytree(source, licenses / owner)
        manifest = {'client': 'spec client', 'version': '4.0', 'target': 'linux-x86_64',
                    'minimum_glibc': minimum, 'source_executable_sha256': digest(binary),
                    'libraries': sorted(Path(name).name for name in libraries),
                    'files': {str(p.relative_to(stage)): digest(p) for p in sorted(stage.rglob('*')) if p.is_file()}}
        (stage / 'manifest.json').write_text(json.dumps(manifest, ensure_ascii=False, indent=2))
        temporary = Path(temp) / output.name
        with tarfile.open(temporary, 'w:xz', preset=3) as archive:
            archive.add(stage, arcname=stage.name)
        with tarfile.open(temporary, 'r:xz') as archive:
            if not archive.getmembers():
                raise RuntimeError('Empty release archive')
        shutil.copyfile(temporary, output)
        output.with_suffix('.xz.sha256').write_text(digest(output) + '  ' + output.name + '\n')
        return manifest


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, default=Path('build-release'))
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    manifest = package(Path(__file__).resolve().parents[1], args.build.resolve(), args.output.resolve())
    print(json.dumps({'archive': str(args.output.resolve()), 'sha256': digest(args.output),
                      'minimum_glibc': manifest['minimum_glibc'], 'libraries': len(manifest['libraries'])}, indent=2))
