"""Exercise Windows packaging with a tiny real PE executable and DLL."""

import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
import zipfile


SOURCE = Path(__file__).with_name('package_spec_windows.py')
SPEC = importlib.util.spec_from_file_location('package_spec_windows', SOURCE)
PACKAGER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(PACKAGER)


@unittest.skipUnless(shutil.which('x86_64-w64-mingw32-gcc'), 'MinGW x64 is required')
class WindowsPackageTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='spec-package-test-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.build = self.root / 'build'
        self.build.mkdir()
        for name in ['spec_client_icon.png', 'languages/russian.txt',
                     'tclient/languages/russian.txt', 'BestClient/languages/russian.txt']:
            for base in [self.root, self.build]:
                path = base / 'data' / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(name.encode())
        self.dll = self.root / 'ddnet-libs/test/windows/lib64/runtime_test.dll'
        self.dll.parent.mkdir(parents=True)
        (self.root / 'dll.c').write_text('__declspec(dllexport) int sample(void) { return 0; }\n')
        (self.root / 'main.c').write_text('__declspec(dllimport) int sample(void); int main(void) { return sample(); }\n')
        self.run_compiler('-shared', self.root / 'dll.c', '-o', self.dll,
                          '-Wl,--out-implib,' + str(self.root / 'libruntime_test.dll.a'))
        self.run_compiler(self.root / 'main.c', '-L' + str(self.root), '-lruntime_test', '-o', self.build / 'DDNet.exe')
        self.output = self.root / 'release/spec-client.zip'

    def run_compiler(self, *args):
        subprocess.run(['x86_64-w64-mingw32-gcc', *args], check=True,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def test_dependency_tree_profile_and_archive(self):
        before = PACKAGER.digest(self.build / 'DDNet.exe')
        manifest = PACKAGER.package(self.root, self.build, self.output)
        self.assertEqual(PACKAGER.digest(self.build / 'DDNet.exe'), before)
        self.assertIn('runtime_test.dll', {name.lower() for name in manifest['dependencies']})
        with zipfile.ZipFile(self.output) as archive:
            prefix = 'spec-client-4.0-win64/'
            self.assertIsNone(archive.testzip())
            self.assertIn(prefix + 'runtime_test.dll', archive.namelist())
            settings = archive.read(prefix + 'user/settings_ddnet.cfg').decode()
            self.assertIn('cl_languagefile "languages/russian.txt"', settings)
            self.assertNotIn('password', settings)
            self.assertNotIn('add_path $USERDIR', archive.read(prefix + 'storage.cfg').decode())
            saved = json.loads(archive.read(prefix + 'manifest.json'))
            self.assertEqual(saved['files'], manifest['files'])
        self.assertTrue(self.output.with_suffix('.zip.sha256').is_file())
        with self.assertRaises(FileExistsError):
            PACKAGER.package(self.root, self.build, self.output)

    def test_missing_runtime_blocks_package(self):
        self.dll.unlink()
        with self.assertRaisesRegex(RuntimeError, 'Unresolved DLL runtime_test.dll'):
            PACKAGER.package(self.root, self.build, self.output)
        self.assertFalse(self.output.exists())

    def test_stale_assets_block_package(self):
        (self.build / 'data/languages/russian.txt').write_text('old version')
        with self.assertRaisesRegex(RuntimeError, 'Outdated release asset'):
            PACKAGER.package(self.root, self.build, self.output)
        self.assertFalse(self.output.exists())

    def test_incompatible_winpthread_is_rejected_before_archiving(self):
        name = 'libwinpthread-1.dll'
        runtime = self.dll.with_name(name)
        self.run_compiler('-shared', self.root / 'dll.c', '-o', runtime,
                          '-Wl,--out-implib,' + str(self.root / 'libruntime_test.dll.a'))
        self.run_compiler(self.root / 'main.c', '-L' + str(self.root), '-lruntime_test', '-o', self.build / 'DDNet.exe')
        (self.root / 'dll.c').write_text('__declspec(dllexport) int outdated(void) { return 0; }\n')
        self.run_compiler('-shared', self.root / 'dll.c', '-o', self.build / name)
        with self.assertRaisesRegex(RuntimeError, 'Incompatible libwinpthread-1.dll: missing exports sample'):
            PACKAGER.package(self.root, self.build, self.output)
        self.assertFalse(self.output.exists())


if __name__ == '__main__':
    unittest.main()
