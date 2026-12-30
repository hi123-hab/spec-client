#!/usr/bin/env python3
"""Package a built Windows x64 client with its complete DLL dependency tree.

Only release assets and a fresh portable profile are included, never the
operator's settings, saved TAS files or account data.
"""

import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import zipfile


SYSTEM_DLLS = {
    'advapi32.dll', 'avrt.dll', 'bcrypt.dll', 'bcryptprimitives.dll',
    'cfgmgr32.dll', 'combase.dll', 'comctl32.dll', 'comdlg32.dll',
    'crypt32.dll', 'cryptbase.dll', 'cryptsp.dll', 'd2d1.dll',
    'd3d11.dll', 'd3d12.dll', 'dbghelp.dll', 'dinput8.dll', 'dnsapi.dll',
    'dwmapi.dll', 'dwrite.dll', 'dxgi.dll', 'gdi32.dll', 'hid.dll',
    'imagehlp.dll', 'imm32.dll', 'iphlpapi.dll', 'kernel32.dll',
    'kernelbase.dll', 'ksuser.dll', 'ktmw32.dll', 'mf.dll', 'mfplat.dll',
    'mfreadwrite.dll', 'mmdevapi.dll', 'msacm32.dll', 'msimg32.dll',
    'msvcrt.dll', 'mswsock.dll', 'ncrypt.dll', 'netapi32.dll', 'normaliz.dll',
    'ntdll.dll', 'ole32.dll', 'oleaut32.dll', 'opengl32.dll', 'powrprof.dll',
    'propsys.dll', 'psapi.dll', 'rpcrt4.dll', 'runtimeobject.dll',
    'secur32.dll', 'setupapi.dll', 'shell32.dll', 'shlwapi.dll',
    'synchronization.dll', 'ucrtbase.dll', 'urlmon.dll', 'user32.dll',
    'userenv.dll', 'usp10.dll', 'uxtheme.dll', 'version.dll',
    'windowscodecs.dll', 'winhttp.dll', 'wininet.dll', 'winmm.dll',
    'winspool.drv', 'wintrust.dll', 'wldap32.dll', 'ws2_32.dll',
    'wtsapi32.dll', 'xinput1_4.dll', 'xinput9_1_0.dll',
}


def digest(path):
    with path.open('rb') as file:
        return sha256(file.read()).hexdigest()


def pe_tables(path):
    output = subprocess.check_output(['x86_64-w64-mingw32-objdump', '-p', path], text=True)
    if 'file format pei-x86-64' not in output:
        raise RuntimeError(f'Not a Windows x64 PE file: {path}')
    return output


def check_winpthread(directory, tables):
    name = 'libwinpthread-1.dll'
    required = set()
    for table in tables:
        block = re.search(r'DLL Name: libwinpthread-1\.dll[^\S\n]*\n((?:[^\n]*\S[^\n]*\n)*)', table, re.IGNORECASE)
        if block:
            required.update(symbol for symbol in re.findall(r'^[ \t]*[0-9a-f]+[ \t]+(?:<none>[ \t]+)?[0-9a-f]+[ \t]+(\w+)[ \t]*$',
                                                            block[1], re.MULTILINE))
    if required:
        exports = pe_tables(directory / name).partition('[Ordinal/Name Pointer] Table')[2]
        missing = required - set(re.findall(r'^[ \t]*\[[ \t]*\d+\][^\n]*?[ \t](\w+)[ \t]*$', exports, re.MULTILINE))
        if missing:
            raise RuntimeError(f'Incompatible {name}: missing exports {", ".join(sorted(missing))}')


def package(root, build, output):
    binary = build / 'DDNet.exe'
    if not binary.is_file():
        raise RuntimeError(f'Missing Windows executable: {binary}')
    output.parent.mkdir(parents=True, exist_ok=True)
    if output.exists() or output.with_suffix('.zip.sha256').exists():
        raise FileExistsError(f'Will not overwrite an existing package: {output}')

    candidates = {path.name.lower(): path for path in root.glob('ddnet-libs/*/windows/lib64/*.dll')}
    candidates.update({path.name.lower(): path for path in build.glob('*.dll')})
    with tempfile.TemporaryDirectory(prefix='spec-win-package-', dir=build) as temp:
        stage = Path(temp) / 'spec-client-4.0-win64'
        stage.mkdir()
        shutil.copy2(binary, stage / binary.name)
        subprocess.run(['x86_64-w64-mingw32-strip', '--strip-unneeded', stage / binary.name], check=True)
        pending = [stage / binary.name]
        # Vulkan's loader may be loaded dynamically rather than through imports.
        if (build / 'CMakeCache.txt').is_file() and 'VULKAN:BOOL=ON' in (build / 'CMakeCache.txt').read_text():
            shutil.copy2(candidates['vulkan-1.dll'], stage / 'vulkan-1.dll')
            pending.append(stage / 'vulkan-1.dll')
        inspected = set()
        dependencies = {}
        tables = []
        while pending:
            path = pending.pop()
            if path.name.lower() in inspected:
                continue
            inspected.add(path.name.lower())
            table = pe_tables(path)
            tables.append(table)
            dependencies[path.name] = re.findall(r'DLL Name: (\S+)', table)
            for name in dependencies[path.name]:
                lower = name.lower()
                if lower in SYSTEM_DLLS or lower.startswith(('api-ms-', 'ext-ms-')):
                    continue
                if lower not in candidates:
                    raise RuntimeError(f'Unresolved DLL {name}, required by {path.name}')
                source = candidates[lower]
                target = stage / source.name
                if not target.exists():
                    shutil.copy2(source, target)
                pending.append(target)

        check_winpthread(stage, tables)
        shutil.copytree(build / 'data', stage / 'data', ignore=shutil.ignore_patterns('kinetix_icon.png'))
        for name in ['spec_client_icon.png', 'languages/russian.txt', 'tclient/languages/russian.txt',
                     'BestClient/languages/russian.txt']:
            if digest(stage / 'data' / name) != digest(root / 'data' / name):
                raise RuntimeError(f'Outdated release asset: {name}')
        (stage / 'user').mkdir()
        (stage / 'user/settings_ddnet.cfg').write_text(
            'cl_languagefile "languages/russian.txt"\ncl_show_welcome 0\n'
            'kx_ui_settings_on 1\nbind insert "toggle cl_clickgui 1 0"\n', encoding='utf-8')
        (stage / 'storage.cfg').write_text(
            '# Portable profile: no existing DDNet settings are changed.\n'
            'add_path user\nadd_path $DATADIR\nadd_path $CURRENTDIR\n', encoding='utf-8')
        (stage / 'Start spec client.bat').write_bytes(
            b'@echo off\r\ncd /d "%~dp0"\r\nstart "spec client" "DDNet.exe" %*\r\n')
        (stage / 'README-RU.txt').write_text(
            'spec client 4.0 — Windows x64\n\n'
            '1. Полностью распакуй архив в доступную для записи папку.\n'
            '2. Запусти Start spec client.bat или DDNet.exe.\n'
            '3. Insert открывает меню функций.\n\n'
            'Русский включён сразу. Смена языка: Информация → Язык.\n'
            'Профиль и записи сохраняются в папке user рядом с клиентом.\n'
            'Настройки другого установленного DDNet не меняются.\n'
            'В архиве нет личных настроек или записей разработчика.\n\n'
            'Поддерживаются OpenGL и Vulkan; драйвер видеокарты устанавливается отдельно.\n'
            'Встроенная запись видео отключена в данной MinGW-сборке.\n', encoding='utf-8-sig')
        for filename in ['license.txt', 'LICENSE']:
            if (root / filename).exists():
                shutil.copy2(root / filename, stage / filename)
        if (root / 'steam_appid.txt').exists():
            shutil.copy2(root / 'steam_appid.txt', stage / 'steam_appid.txt')
        manifest = {
            'client': 'spec client', 'version': '4.0', 'target': 'windows-x86_64',
            'source_executable_sha256': digest(binary), 'dependencies': dependencies,
            'files': {str(path.relative_to(stage)): digest(path) for path in sorted(stage.rglob('*')) if path.is_file()},
        }
        (stage / 'manifest.json').write_text(json.dumps(manifest, ensure_ascii=False, indent=2), encoding='utf-8')
        temporary_zip = Path(temp) / output.name
        with zipfile.ZipFile(temporary_zip, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=6) as archive:
            for path in sorted(stage.rglob('*')):
                if path.is_file():
                    archive.write(path, path.relative_to(stage.parent).as_posix())
        with zipfile.ZipFile(temporary_zip) as archive:
            error = archive.testzip()
            if error:
                raise RuntimeError(f'ZIP verification failed: {error}')
        shutil.copyfile(temporary_zip, output)
        output.with_suffix('.zip.sha256').write_text(digest(output) + '  ' + output.name + '\n')
        return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, default=Path('build-win64'))
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    manifest = package(root, args.build.resolve(), args.output.resolve())
    print(json.dumps({'zip': str(args.output.resolve()), 'sha256': digest(args.output),
                      'files': len(manifest['files']), 'dlls': len(manifest['dependencies']) - 1}, indent=2))


if __name__ == '__main__':
    main()
