"""Exercise Linux packaging on a tiny ELF fixture, not the operator profile."""

import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile
import unittest


SPEC = importlib.util.spec_from_file_location('package_spec_linux', Path(__file__).with_name('package_spec_linux.py'))
PACKAGER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PACKAGER)


@unittest.skipUnless(shutil.which('cc') and shutil.which('patchelf'), 'ELF toolchain and patchelf required')
class LinuxPackageTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='spec-linux-package-test-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.build = self.root / 'build'
        self.build.mkdir()
        for name in ['spec_client_icon.png', 'languages/russian.txt']:
            for base in [self.root, self.build]:
                path = base / 'data' / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(name.encode())
        for name in ['LICENSE', 'license.txt']:
            (self.root / name).write_text('Fixture license\n')
        (self.root / 'lib.c').write_text('int example(void) { return 0; }\n')
        (self.root / 'main.c').write_text('int example(void); int main(void) { return example(); }\n')
        subprocess.run(['cc', '-shared', '-fPIC', self.root / 'lib.c', '-o', self.build / 'libexample.so'], check=True)
        subprocess.run(['cc', self.root / 'main.c', '-L' + str(self.build), '-lexample',
                        '-Wl,-rpath,' + str(self.build), '-o', self.build / 'DDNet'], check=True)
        self.output = self.root / 'release/spec-client-linux.tar.xz'

    def test_bundle_hashes_profile_and_launcher(self):
        original = PACKAGER.digest(self.build / 'DDNet')
        manifest = PACKAGER.package(self.root, self.build, self.output)
        self.assertEqual(original, PACKAGER.digest(self.build / 'DDNet'))
        self.assertIn('libexample.so', manifest['libraries'])
        self.assertNotIn('libc.so.6', manifest['libraries'])
        extract = self.root / 'extracted'
        with tarfile.open(self.output) as archive:
            archive.extractall(extract, filter='data')
        stage = extract / 'spec-client-4.0-linux-x86_64'
        result = subprocess.run([stage / 'spec-client'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('cl_languagefile "languages/russian.txt"', (stage / 'user/settings_ddnet.cfg').read_text())
        self.assertNotIn('add_path $USERDIR', (stage / 'storage.cfg').read_text())
        saved = json.loads((stage / 'manifest.json').read_text())
        for name, checksum in saved['files'].items():
            self.assertEqual(PACKAGER.digest(stage / name), checksum)
        self.assertTrue(self.output.with_suffix('.xz.sha256').exists())
        with self.assertRaises(FileExistsError):
            PACKAGER.package(self.root, self.build, self.output)

    def test_stale_assets_block_release(self):
        (self.build / 'data/languages/russian.txt').write_text('stale')
        with self.assertRaisesRegex(RuntimeError, 'Outdated release asset'):
            PACKAGER.package(self.root, self.build, self.output)
        self.assertFalse(self.output.exists())


if __name__ == '__main__':
    unittest.main()
