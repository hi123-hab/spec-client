"""Check actual worker results, stale-root cadence and relation changes on Linux."""
import argparse
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', nargs='?', type=Path, default=Path('build-release'))
    args = parser.parse_args()
    build = args.build.resolve()
    target = build / 'CMakeFiles/game-client.dir'
    link = [arg for arg in shlex.split((target / 'link.txt').read_text())
            if not arg.startswith('-Wl,--dependency-file')]
    flags = []
    for row in (target / 'flags.make').read_text().splitlines():
        if row.startswith(('CXX_DEFINES = ', 'CXX_INCLUDES = ', 'CXX_FLAGS = ')):
            flags.extend(shlex.split(row.split(' = ', 1)[1]))
    # The test includes this one implementation to inspect its private mailbox.
    # No test-only accessors or synchronization are added to the game client.
    link.remove('CMakeFiles/game-client.dir/src/game/client/components/kinetix/attack/attack.cpp.o')
    source = Path(__file__).with_name('helpers_worker_test.cpp').resolve()
    with tempfile.TemporaryDirectory(prefix='helpers-worker-', dir=build) as temp:
        obj = Path(temp) / 'test.o'
        binary = Path(temp) / 'test'
        subprocess.run([link[0], *flags, '-fno-access-control', '-c', source, '-o', obj], cwd=build, check=True)
        link[link.index('-o') + 1] = binary
        subprocess.run([*link, obj, '-Wl,--wrap=main'], cwd=build, check=True)
        return subprocess.run([binary, build / 'data/maps/dm1.map'], cwd=build).returncode


if __name__ == '__main__':
    raise SystemExit(main())
