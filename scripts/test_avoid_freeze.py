"""Run the Avoid regression against a Linux CMake (Unix Makefiles) release build.

Pass --server for a loopback smoke test using Xvfb, xdotool and DDNet-Server.
"""
import argparse
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', nargs='?', type=Path, default=Path('build-release'))
    parser.add_argument('--server', action='store_true')
    parser.add_argument('--map', action='append', type=Path, default=[], help='also check all map spawns against the three automatic Helpers zones')
    parser.add_argument('--frames', action='store_true', help='measure Wall, Hook, Fire and Bodyguard frame times')
    parser.add_argument('--baseline', type=Path, help='also benchmark this DDNet executable with --frames')
    args = parser.parse_args()
    if args.baseline and not args.frames:
        parser.error('--baseline requires --frames')
    build = args.build.resolve()
    target = build / 'CMakeFiles/game-client.dir'
    link = [arg for arg in shlex.split((target / 'link.txt').read_text())
            if not arg.startswith('-Wl,--dependency-file')]
    flags = []
    for line in (target / 'flags.make').read_text().splitlines():
        if line.startswith(('CXX_DEFINES = ', 'CXX_INCLUDES = ', 'CXX_FLAGS = ')):
            flags.extend(shlex.split(line.split(' = ', 1)[1]))
    src = Path(__file__).resolve().with_name('spec_helpers_test.cpp')
    with tempfile.TemporaryDirectory(prefix='avoid-', dir=build) as tmp:
        binary = Path(tmp) / 'test'
        obj = Path(tmp) / 'test.o'
        # Allow the harness to wire a real, disconnected engine to the game
        # and advance its clock without test-only setters in production code.
        subprocess.run([link[0], *flags, '-fno-access-control', '-c', src, '-o', obj], check=True, cwd=build)
        link[link.index('-o') + 1] = binary
        subprocess.run([*link, obj, '-Wl,--wrap=main'], check=True, cwd=build)
        subprocess.run([binary, '--spec', build / 'data/maps/dm1.map'], check=True, cwd=build)
        for map_path in args.map:
            map_path = map_path.resolve()
            description = subprocess.check_output([binary, '--spec-map', map_path], text=True, cwd=build)
            spawns = [tuple(map(int, row.split()[1:])) for row in description.splitlines() if row.startswith('spawn ')]
            if not spawns:
                raise RuntimeError(f'No spawn entities in {map_path}')
            for x, y in spawns:
                for zone in (1, 2, 3):
                    subprocess.run([binary, '--zone-travel', map_path, str(x), str(y), str(zone)], check=True, cwd=build)
        subprocess.run([binary, '--learning', build / 'data/maps/dm1.map'], check=True, cwd=tmp)
        result = subprocess.run([binary, build / 'data/maps/dm1.map', '--layers', Path(tmp) / 'layers.map'], cwd=build)
        if result.returncode:
            return result.returncode
        if args.server or args.frames:
            smoke = Path(__file__).resolve().with_name('avoid_freeze_server.py')
            command = ['xvfb-run', '-a', sys.executable, smoke, build, binary]
            if args.server:
                subprocess.run(command, check=True)
            if args.frames:
                if args.baseline:
                    print(f'Baseline: {args.baseline.resolve()}', flush=True)
                    subprocess.run([*command, '--frames', '--client', args.baseline.resolve()], check=True)
                print(f'Current: {build / "DDNet"}', flush=True)
                subprocess.run([*command, '--frames'], check=True)
                subprocess.run([*command, '--frames', '--guard-control'], check=True)
                subprocess.run([*command, '--frames', '--guard'], check=True)
        return result.returncode


if __name__ == '__main__':
    sys.exit(main())
