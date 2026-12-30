"""Run native TAS save/load and multi-dummy playback checks in a temporary profile."""
import argparse
from hashlib import sha256
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', nargs='?', type=Path, default=Path('build-release'))
    parser.add_argument('--take', action='append', type=Path, default=[], help='load an existing take read-only')
    parser.add_argument('--tas-object', type=Path, help='use a development TAS object with the same class layout')
    parser.add_argument('--objects', type=Path, help='directory with matching development client objects')
    args = parser.parse_args()
    build = args.build.resolve()
    target = build / 'CMakeFiles/game-client.dir'
    link = [arg for arg in shlex.split((target / 'link.txt').read_text()) if not arg.startswith('-Wl,--dependency-file')]
    if args.objects:
        for index, arg in enumerate(link):
            if arg.startswith('CMakeFiles/game-client.dir/src/') and arg.endswith('.cpp.o'):
                replacement = args.objects.resolve() / (Path(arg).name.removesuffix('.cpp.o') + '.o')
                if replacement.exists():
                    link[index] = str(replacement)
    if args.tas_object:
        name = str(args.objects.resolve() / 'tas.o') if args.objects else 'CMakeFiles/game-client.dir/src/game/client/components/kinetix/tas.cpp.o'
        link[link.index(name)] = str(args.tas_object.resolve())
    flags = []
    for row in (target / 'flags.make').read_text().splitlines():
        if row.startswith(('CXX_DEFINES = ', 'CXX_INCLUDES = ', 'CXX_FLAGS = ')):
            flags.extend(shlex.split(row.split(' = ', 1)[1]))
    takes = [path.resolve() for path in args.take]
    saved = {path: sha256(path.read_bytes()).hexdigest() for path in takes}
    source = Path(__file__).with_name('tas_replay_test.cpp').resolve()
    with tempfile.TemporaryDirectory(prefix='tas-replay-', dir=build) as temp:
        home = Path(temp)
        obj, binary = home / 'test.o', home / 'test'
        subprocess.run([link[0], *flags, '-O1', '-fno-access-control', '-c', source, '-o', obj], cwd=build, check=True)
        link[link.index('-o') + 1] = binary
        subprocess.run([*link, obj, '-Wl,--wrap=main', '-Wl,--wrap=_ZN11CGameClient4EchoEPKc'], cwd=build, check=True)
        env = dict(os.environ, HOME=str(home), XDG_DATA_HOME=str(home / '.local/share'),
                   XDG_CONFIG_HOME=str(home / '.config'), XDG_CACHE_HOME=str(home / '.cache'))
        result = subprocess.run([binary, build / 'data/maps/dm1.map', home / 'roundtrip.tas', *takes], cwd=home, env=env)
    assert all(sha256(path.read_bytes()).hexdigest() == checksum for path, checksum in saved.items()), 'An existing take was changed'
    return result.returncode


if __name__ == '__main__':
    raise SystemExit(main())
