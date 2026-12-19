"""RickyOS default avatars: line-art SVG sources, generated resources and storage."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

from test_rickyos_navigation_icons import NODE, sharp_available

ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / 'src/components/icons/rickyAvatars.h'
SCRIPT = ROOT / 'scripts/build_rickyos_avatars.cjs'
SOURCES = ROOT / 'src/images/sources/rickyos/avatars'
# Settings store "@avatar:<index>": this order is persistent and must never change.
ORDER = ['girl', 'boy', 'woman', 'man', 'mid_woman', 'mid_man', 'old_woman', 'old_man']


class RickyAvatarTest(unittest.TestCase):
    def test_eight_portraits_in_persistent_order(self):
        text = HEADER.read_text()
        self.assertIn('inline constexpr const uint8_t* ALL[] = {' + ', '.join(ORDER) + '};', text)
        self.assertIn('inline constexpr int COUNT = 8;', text)
        self.assertIn('inline constexpr int SIZE = 160;', text)
        for name in ORDER:
            self.assertTrue((SOURCES / f'{name}.svg').exists(), name)
            body = re.search(rf'uint8_t {name}\[\] = \{{([^}}]+)\}}', text).group(1)
            data = bytes(int(value, 16) for value in re.findall(r'0x([0-9A-F]{2})', body))
            self.assertEqual(len(data), 160 * 20, name)
            ink = sum(bin(byte ^ 0xFF).count('1') for byte in data)
            self.assertTrue(2000 < ink < 16000, name)  # line art, not a blank or a filled disc

    @unittest.skipUnless(sharp_available(), 'regeneration requires developer Node.js + sharp')
    def test_regeneration_matches_checked_in_header_and_sources(self):
        sources = {path.name: path.read_bytes() for path in SOURCES.glob('*.svg')}
        with tempfile.TemporaryDirectory(prefix='ricky-avatars-') as directory:
            output = Path(directory) / 'avatars.h'
            subprocess.run([NODE, str(SCRIPT), '--out', str(output)], check=True, capture_output=True)
            self.assertEqual(output.read_bytes(), HEADER.read_bytes())
        self.assertEqual({path.name: path.read_bytes() for path in SOURCES.glob('*.svg')}, sources)

    def test_avatar_setting_and_drawing(self):
        profile = (ROOT / 'src/components/RickyProfile.cpp').read_text()
        self.assertIn('constexpr char PRESET_PREFIX[] = "@avatar:";', profile)
        self.assertIn('return index < kPresetAvatarCount ? index : -1;', profile)
        # Area-sampled like the brand badge, never enlarged past the source.
        self.assertIn('const int drawn = std::min(size, SOURCE);', profile)
        self.assertIn('covered * 16 >= 7 * (sy1 - sy0) * (sx1 - sx0)', profile)
        self.assertIn('return setAvatar(target);', profile)  # imports share the rollback path
        picker = (ROOT / 'src/activities/settings/RickyAvatarPickerActivity.cpp').read_text()
        self.assertIn('snprintf(value, sizeof(value), "@avatar:%d", index - 1)', picker)
        self.assertIn('FileBrowserActivity::Mode::PickAvatar', picker)
        self.assertIn('int listCount() const override { return 1 + RickyProfile::kPresetAvatarCount + 1; }',
                      (ROOT / 'src/activities/settings/RickyAvatarPickerActivity.h').read_text())

    def test_samos_has_no_builtin_avatars(self):
        # SamOS v1.7: the nine v1.6 animals are gone, changing the avatar
        # goes straight to the SD picker, and a stored "@avatar:<n>"
        # degrades to the default avatar with a prompt instead of blank.
        header = (ROOT / 'src/components/RickyProfile.h').read_text()
        self.assertIn('#ifdef SAMOS_PRODUCT\n    0;', header)
        profile = (ROOT / 'src/components/RickyProfile.cpp').read_text()
        for animal in ('drawSamCat', 'drawSamDog', 'drawSamSheep', 'SamAvatarCanvas'):
            self.assertNotIn(animal, profile)
        self.assertIn('bool hasLegacyPresetAvatar()', profile)
        self.assertIn('!hasLegacyPresetAvatar()', profile)  # never opened as an SD path
        picker = (ROOT / 'src/activities/settings/RickyAvatarPickerActivity.cpp').read_text()
        self.assertIn('void RickyAvatarPickerActivity::onEnter()', picker)
        self.assertIn('STR_RICKY_AVATAR_LEGACY_HINT', picker)
        # The shared solid-speaker glyph serves the dictionary; the home
        # vocab card dropped its speaker icon in v2.7 (發音 button instead).
        icon = (ROOT / 'src/components/SamSpeakerIcon.h').read_text()
        self.assertIn('samDrawSpeakerIcon', icon)
        self.assertNotIn('vocabSpeaker',
                         (ROOT / 'src/activities/home/InxRecentActivity.cpp').read_text())
        self.assertIn('samDrawSpeakerIcon(renderer, Rect{',
                      (ROOT / 'src/activities/apps/dictionary/DictionaryActivity.cpp').read_text())


if __name__ == '__main__':
    unittest.main()
