"""SamOS Standby & power-off page: styles move to Standby, power-off keeps three screens."""
from pathlib import Path
import unittest

from test_reading_ui_regressions import method, run_cpp

ROOT = Path(__file__).resolve().parents[2]


def read(rel):
    return (ROOT / rel).read_text()


class SamStandbyPowerOffTest(unittest.TestCase):
    def test_power_off_screen_follows_standby(self):
        body = method(read('src/CrossPointSettings.cpp'), 'uint8_t CrossPointSettings::samSleepScreenMode() const')
        program = r'''
#include <cassert>
#include <cstdint>
struct CrossPointSettings {
  enum { DARK = 0, LIGHT, CUSTOM, COVER, BLANK, COVER_CUSTOM, QUICK_RESUME, TRANSPARENT };
  enum { SAM_STANDBY_PICTURE = 0, SAM_STANDBY_CALENDAR, SAM_STANDBY_COVER, SAM_STANDBY_KEEP_PAGE };
  enum { SAM_POWER_OFF_SAME = 0, SAM_POWER_OFF_DEFAULT, SAM_POWER_OFF_BLANK };
  uint8_t sleepScreen = LIGHT, samStandbyFace = 0, samPowerOffScreen = 0;
  uint8_t samSleepScreenMode() const;
};
''' + body + r'''
int main() {
  using S = CrossPointSettings;
  S s;
  s.samPowerOffScreen = S::SAM_POWER_OFF_SAME;
  s.samStandbyFace = S::SAM_STANDBY_PICTURE; assert(s.samSleepScreenMode() == S::CUSTOM);
  s.samStandbyFace = S::SAM_STANDBY_COVER; assert(s.samSleepScreenMode() == S::COVER_CUSTOM);
  s.samStandbyFace = S::SAM_STANDBY_KEEP_PAGE; assert(s.samSleepScreenMode() == S::QUICK_RESUME);
  // A stopped clock must not look like Standby: the rest screen instead.
  s.samStandbyFace = S::SAM_STANDBY_CALENDAR; assert(s.samSleepScreenMode() == S::LIGHT);
  s.samPowerOffScreen = S::SAM_POWER_OFF_BLANK; assert(s.samSleepScreenMode() == S::BLANK);
  s.samPowerOffScreen = S::SAM_POWER_OFF_DEFAULT; assert(s.samSleepScreenMode() == S::LIGHT);
  s.sleepScreen = S::DARK; assert(s.samSleepScreenMode() == S::DARK);
}
'''
        run_cpp(program, defines=('SAMOS_LEGACY_PRODUCT',))

    def test_old_sleep_screen_choice_moves_to_standby_once(self):
        source = read('src/CrossPointSettings.cpp')
        start = source.index('if (doc["samPowerOffScreen"].isNull()) {')
        migration = source[start:source.index('} else {', start)]
        self.assertIn('samStandbyFace = SAM_STANDBY_COVER;', migration)
        self.assertIn('samStandbyFace = SAM_STANDBY_KEEP_PAGE;', migration)
        self.assertIn('samPowerOffScreen = SAM_POWER_OFF_BLANK;', migration)
        self.assertIn('needsResave = true;', migration)
        self.assertIn('doc["samPowerOffScreen"] = samPowerOffScreen;', source)

    def test_page_has_two_tabs_and_style_dependent_rows(self):
        page = read('src/activities/apps/standby/SamStandbySettingsActivity.cpp')
        rows = method(page, 'void SamStandbySettingsActivity::rebuildRows()')
        off = rows[:rows.index('return;')]
        self.assertIn('add(PowerOffScreen);', off)
        self.assertIn('add(AutoPowerOff);', off)
        self.assertNotIn('add(Style);', off)
        # Picking and downloading only for the picture; fit, filter and corner for picture and cover.
        self.assertIn('if (SETTINGS.samStandbyFace == Settings::SAM_STANDBY_PICTURE) {', rows)
        self.assertIn('if (showsPicture()) {', rows)
        self.assertIn('buildTabBar(screen);', page)
        header = read('src/activities/apps/standby/SamStandbySettingsActivity.h')
        self.assertIn('class SamStandbySettingsActivity final : public UiTabListActivity', header)
        for language in ('chinese', 'english'):
            strings = read(f'lib/I18n/translations/{language}.yaml')
            for key in ('STR_SAM_TAB_STANDBY', 'STR_SAM_TAB_POWER_OFF', 'STR_SAM_POWERED_OFF',
                        'STR_SAM_STANDBY_STYLE_COVER', 'STR_SAM_STANDBY_STYLE_KEEP', 'STR_SAM_MINUTES_N'):
                self.assertRegex(strings, rf'(?m)^{key}: "')

    def test_standby_faces(self):
        standby = read('src/activities/apps/standby/StandbyActivity.cpp')
        self.assertIn('return makeUniqueNoThrow<KeepPageFace>();', standby)
        keep = read('src/activities/apps/standby/KeepPageFace.cpp')
        self.assertIn('renderer.displayBuffer(HalDisplay::FAST_REFRESH);', keep)
        self.assertNotIn('clearScreen', keep)
        face = read('src/activities/apps/standby/WallpaperFace.cpp')
        enter = method(face, 'void WallpaperFace::onEnter()')
        self.assertIn('currentCoverBmp()', enter)
        self.assertIn('path_ = kPicture;', enter)  # no book: the picture
        native = method(face, 'bool WallpaperFace::renderNative(')
        self.assertIn('filtered()', native)  # a filter is drawn B/W
        sleep = read('src/activities/boot_sleep/SleepActivity.cpp')
        self.assertIn('drawSamStandbyIndicator(renderer, true)', sleep)
        self.assertNotIn('SETTINGS.sleepScreen ==', sleep)


if __name__ == '__main__':
    unittest.main()
