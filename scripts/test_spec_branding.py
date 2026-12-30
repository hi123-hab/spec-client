"""Regressions for spec client branding, Russian UI labels and legacy settings."""

import importlib.util
from pathlib import Path
import re
import unittest

from PIL import Image


ROOT = Path(__file__).resolve().parents[1]
GUI = ROOT / 'src/game/client/components/kinetix/clickgui.cpp'


def translations(path):
    lines = path.read_text(encoding='utf-8').splitlines()
    result = {}
    index = 0
    while index < len(lines):
        line = lines[index]
        index += 1
        if not line or line.startswith('#'):
            continue
        context = ''
        if line.startswith('['):
            assert line.endswith(']'), (path, index, line)
            context = line[1:-1]
            line = lines[index]
            index += 1
        replacement = lines[index]
        index += 1
        assert replacement.startswith('== '), (path, index, replacement)
        key = context, line
        if context == 'spec client':
            assert key not in result, ('duplicate', key)
            assert replacement[3:], ('empty', key)
        if replacement[3:]:
            result[key] = replacement[3:]
    return result


class SpecBrandingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.gui = GUI.read_text()
        cls.ru = translations(ROOT / 'data/languages/russian.txt')

    def test_static_ui_labels(self):
        labels = set(re.findall(r'\{ERowType::\w+, "([^"\n]+)"', self.gui))
        labels.update(re.findall(r'KX_CONTAINER_ROW\("([^"\n]+)"', self.gui))
        technical = {'App ID', 'CPU', 'Discord RPC', 'ESP', 'English', 'FOV', 'FPS',
                     'ID', 'IRC', 'Links', 'LuaCT', 'NSIF', 'OpenGL 4.6', 'PPS',
                     'RAM', 'RAMCPU', 'TPS', 'Vulkan 1.4', 'X', 'Y', 'spec client', 'Русский'}
        missing = labels - technical - {key for context, key in self.ru if context == 'spec client'}
        self.assertEqual(sorted(missing), [])

    def test_format_parameters_are_preserved(self):
        pattern = re.compile(r'%(?:\d+\$)?[-+ #0]*\d*(?:\.\d+)?(?:ll|l|z)?[sdiufgxX%]')
        for (context, key), value in self.ru.items():
            if context == 'spec client':
                self.assertEqual(pattern.findall(key), pattern.findall(value), key)

    def test_no_legacy_brand_in_ui_rows(self):
        labels = re.findall(r'\{ERowType::\w+, "([^"\n]+)"', self.gui)
        self.assertFalse(any('kinetix' in label.lower() for label in labels))
        self.assertNotIn('t.me/KinetixClient', self.gui)
        self.assertNotIn('tiktok.com/@KinetixClient', self.gui)
        for path in [GUI, ROOT / 'CMakeLists.txt', GUI.with_name('irc.cpp')]:
            self.assertNotIn('kinetix_icon.png', path.read_text(), str(path))

    def test_original_icon_is_reproducible(self):
        path = ROOT / 'scripts/generate_spec_icon.py'
        spec = importlib.util.spec_from_file_location('spec_icon', path)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        with Image.open(ROOT / 'data/spec_client_icon.png') as icon:
            self.assertEqual(icon.size, (256, 256))
            self.assertEqual(icon.mode, 'RGBA')
            self.assertEqual(icon.tobytes(), module.render().tobytes())
            self.assertEqual(icon.getpixel((0, 0))[3], 0)

    def test_settings_and_tas_compatibility(self):
        config = (ROOT / 'src/engine/shared/config_variables.h').read_text()
        for name in ['kx_helpers', 'kx_target_all', 'kx_auto_main', 'kx_bot_kill_on_freeze',
                     'kx_tas_format', 'kx_arrayinfo_logo', 'kx_irc_nameplate_tag']:
            self.assertRegex(config, rf'MACRO_CONFIG_\w+\([^\n]*, {name}, [^\n]*CFGFLAG_SAVE')
        self.assertIn('g_TasFormatOpts[] = {"spec client", "KRX"}', self.gui)
        self.assertIn('"Kinetix/TAS"', self.gui)  # old files remain loadable
        self.assertIn('"ff3db8b0"', config)
        self.assertIn('"ff151c24"', config)

    def test_unicode_layout_and_language_refresh(self):
        self.assertIn('str_utf8_offset_bytes_to_chars(Try.c_str(), Try.size())', self.gui)
        self.assertIn('SearchMatchName(Localize(Row.pName, "spec client"))', self.gui)
        self.assertIn('str_utf8_find_nocase(p, g_SearchQuery)', self.gui)
        game = (ROOT / 'src/game/client/gameclient.cpp').read_text()
        change = game.split('void CGameClient::HandleLanguageChanged()', 1)[1].split('\n}', 1)[0]
        self.assertIn('"BestClient/%s"', change)

    def test_language_buttons_supply_console_client_id(self):
        for command in ['cl_languagefile languages/russian.txt', 'cl_languagefile \\"\\"']:
            self.assertIn(f'Console()->ExecuteLine("{command}", IConsole::CLIENT_ID_UNSPECIFIED)', self.gui)


if __name__ == '__main__':
    unittest.main()
