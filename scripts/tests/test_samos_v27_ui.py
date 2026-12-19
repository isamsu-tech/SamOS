"""SamOS v2.7 UI: unified status bar, daily-word card, SD-card storage icon."""
import os
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


def read(rel):
    return (ROOT / rel).read_text()


class StatusBarSpecTest(unittest.TestCase):
    def test_spec_constants(self):
        spec = read('src/components/StatusBarSpec.h')
        for needle in ('kHeight = 36', 'kBatteryWidth = 28', 'kBatteryHeight = 17',
                       'kFontId = UI_10_FONT_ID', 'kEdgeInset = 20',
                       'kTextTopOffset = 3', 'kReaderLaneHeight = 28',
                       'kHeaderHeight = kHeight + 42'):
            self.assertIn(needle, spec)

    def test_all_surfaces_derive_from_spec(self):
        inx_metrics = read('src/components/themes/inx/InxTheme.h')
        self.assertIn('metrics.batteryWidth = StatusBarSpec::kBatteryWidth', inx_metrics)
        self.assertIn('metrics.batteryBarHeight = StatusBarSpec::kHeight', inx_metrics)
        self.assertIn('metrics.headerHeight = StatusBarSpec::kHeaderHeight', inx_metrics)
        self.assertIn('metrics.statusBarVerticalMargin = StatusBarSpec::kReaderLaneHeight',
                      inx_metrics)
        self.assertIn('StatusBarSpec::kHeight;', read('src/activities/MainTab.h'))
        inx = read('src/components/themes/inx/InxTheme.cpp')
        self.assertIn('constexpr int numericFontId = StatusBarSpec::kFontId', inx)
        base = read('src/components/themes/BaseTheme.cpp')
        # FUI header (incl. upstream-style) + reader bottom lane.
        self.assertIn('status.battery.glyphWidth = static_cast<int16_t>(StatusBarSpec::kBatteryWidth)',
                      base)
        self.assertIn('const int16_t strip = static_cast<int16_t>(StatusBarSpec::kHeight)', base)
        self.assertIn('constexpr int textFontId = StatusBarSpec::kFontId', base)
        self.assertIn('textY += StatusBarSpec::kTextTopOffset', base)
        self.assertIn('StatusBarSpec::kFontId', read('src/components/UiAppHelpers.h'))
        home = read('src/activities/home/InxRecentActivity.cpp')
        self.assertIn('layout.status = Rect{x, content.y, w, StatusBarSpec::kHeight}', home)
        self.assertIn('StatusBarSpec::kBatteryWidth - 1', home)


class DailyVocabTest(unittest.TestCase):
    def test_date_and_index_arithmetic(self):
        code = r'''
#include <cassert>
#include <cstdio>
#include "activities/home/SamDailyVocab.h"
int main() {
  using namespace samDailyVocab;
  assert(daysFromCivil(1970, 1, 1) == 0);
  assert(daysFromCivil(1970, 1, 2) == 1);
  assert(daysFromCivil(2026, 12, 16) - daysFromCivil(2026, 12, 15) == 1);
  assert(daysFromCivil(2027, 1, 1) - daysFromCivil(2026, 12, 31) == 1);
  assert(daysFromCivil(2024, 3, 1) - daysFromCivil(2024, 2, 28) == 2);  // leap
  assert(daysFromCivil(2026, 3, 1) - daysFromCivil(2026, 2, 28) == 1);
  assert(advanceIndex(1081, 2817, 1) == 1082);
  assert(advanceIndex(2816, 2817, 1) == 0);       // wrap at file end
  assert(advanceIndex(0, 2817, -1) == 2816);      // manual previous wraps
  assert(advanceIndex(10, 100, 365) == 75);       // long absence
  assert(advanceIndex(5, 0, 1) == -1);            // empty vocab
  std::printf("ok\n");
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = pathlib.Path(tmp) / 'daily.cpp'
            src.write_text(code)
            exe = pathlib.Path(tmp) / 'daily'
            # TMPDIR inside the test dir: /tmp may be full of build scratch.
            env = dict(os.environ, TMPDIR=tmp)
            subprocess.run(['g++', '-std=c++17', '-I', str(ROOT / 'src'),
                            str(src), '-o', str(exe)], check=True, env=env)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertEqual(out.stdout.strip(), 'ok')

    def test_card_wiring(self):
        home = read('src/activities/home/InxRecentActivity.cpp')
        self.assertNotIn('vocabSpeaker', home)
        self.assertNotIn('samDrawSpeakerIcon', home)
        self.assertIn('samLoadDailyVocab();', home)
        self.assertIn('/samos/vocab_daily.txt', home)
        self.assertIn('"%d/%d", shown, total', home)
        self.assertIn('{tr(STR_SAM_PREV_WORD), tr(STR_SAM_PRONOUNCE), tr(STR_SAM_NEXT_WORD)}',
                      home)
        self.assertIn('samRefreshDailyVocab()', home)
        self.assertIn('STR_SAM_PRONOUNCE: "發音"',
                      read('lib/I18n/translations/chinese-tw.yaml'))


class StorageIconTest(unittest.TestCase):
    def test_sd_card_icon_replaces_ring(self):
        page_ui = read('src/components/RickyPageUi.h')
        self.assertIn('inline void sdCardIcon(', page_ui)
        self.assertNotIn('usageRing', page_ui)
        storage = read('src/activities/home/RickyStorageActivity.cpp')
        self.assertIn('RickyPageUi::sdCardIcon(', storage)
        self.assertNotIn('usageRing', storage)
        # Percentage printed under the icon, not in a ring centre.
        self.assertIn('iconBoxRect.y + iconH + 2', storage)


if __name__ == '__main__':
    unittest.main()
