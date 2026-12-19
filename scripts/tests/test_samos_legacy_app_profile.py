"""Compile the real app catalog in product/stock profiles and preserve stable IDs."""
import configparser
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
DIRECTORIES = ('sudoku', 'sokoban', 'chinese-chess', 'minesweeper', '2048', 'avatar', 'buddy', 'pixel-switch', 'woodfish',
               'airpage')


class SamAppProfileTest(unittest.TestCase):
    def test_catalog_profiles_and_visibility_masks(self):
        source = (ROOT / 'src/activities/apps/AppsMenuActivity.cpp').read_text()
        # The SamOS nine-grid catalog is a separate product table; this test
        # compiles the SamOS/stock catalog, so drop the SamOS block.
        source = re.sub(r'#ifdef SAMOS_PRODUCT\n// SamOS apps page.*?#else\n', '', source, flags=re.S)
        source = source.replace('};\n#endif\n\nconstexpr int kAppCount', '};\n\nconstexpr int kAppCount', 1)
        catalog = source.split('using appVisibility::appBit;', 1)[1].split('}  // namespace', 1)[0]
        catalog = 'using appVisibility::appBit;' + catalog
        routes = sorted(set(re.findall(r'&ActivityManager::(\w+)', catalog)))
        titles = sorted(set(re.findall(r'StrId::(\w+)', catalog)))
        icons = sorted(set(re.findall(r'UIIcon::(\w+)', catalog)))
        program = '''
#include "AppVisibility.h"
#include <cassert>
#include <cstdint>
enum class StrId { TITLES };
enum class UIIcon { ICONS };
struct ActivityManager { ROUTES };
CATALOG
int main() {
  using appVisibility::AppId;
  using appVisibility::appBit;
  constexpr AppId removed[] = {AppId::Sudoku, AppId::Sokoban, AppId::ChineseChess,
                             AppId::Minesweeper, AppId::Game2048, AppId::UglyAvatar,
                             AppId::Buddy, AppId::PixelSwitch, AppId::Woodfish, AppId::AirPage};
  constexpr AppId tools[] = {AppId::Gomoku, AppId::Calculator,
                             AppId::FileTransfer, AppId::ReadingStats,
                             AppId::Standby, AppId::OpdsBrowser};
  for (auto id : tools) {
    bool found=false;
    for (auto entry : kAppEntries) found |= entry.id == id;
    assert(found);
  }
  for (auto id : removed) {
    bool found=false;
    for (auto entry : kAppEntries) found |= entry.id == id;
#ifdef SAMOS_LEGACY_PRODUCT
    assert(!found);
#else
#ifdef ENABLE_CHINESE_VERSION
    assert(found);
#else
    assert(found == (id != AppId::ChineseChess));
#endif
#endif
  }
#ifdef SAMOS_LEGACY_PRODUCT
#ifdef ENABLE_CHINESE_VERSION
  static_assert(kAppCount == 7);
#else
  static_assert(kAppCount == 6);
#endif
#else
#ifdef ENABLE_CHINESE_VERSION
  static_assert(kAppCount == 17);
#else
  static_assert(kAppCount == 15);
#endif
#endif
  constexpr AppId expected[] = {AppId::FileTransfer, AppId::OpdsBrowser,
#ifdef ENABLE_CHINESE_VERSION
    AppId::WeRead,
#endif
#ifndef SAMOS_LEGACY_PRODUCT
    AppId::AirPage,
#endif
    AppId::ReadingStats,
#ifndef SAMOS_LEGACY_PRODUCT
    AppId::Sudoku,
#endif
    AppId::Gomoku,
#ifndef SAMOS_LEGACY_PRODUCT
    AppId::Sokoban,
#ifdef ENABLE_CHINESE_VERSION
    AppId::ChineseChess,
#endif
    AppId::Minesweeper, AppId::Game2048, AppId::UglyAvatar, AppId::Buddy, AppId::PixelSwitch,
#endif
    AppId::Calculator,
#ifndef SAMOS_LEGACY_PRODUCT
    AppId::Woodfish,
#endif
    AppId::Standby};
  static_assert(sizeof(expected) / sizeof(expected[0]) == kAppCount);
  for (int i=0; i<kAppCount; ++i) assert(kAppEntries[i].id == expected[i]);
  // Every persisted visibility combination still maps to the correct sparse IDs.
  for (uint32_t mask=0; mask<(1u<<17); ++mask) {
    int visible=0;
    for (int i=0;i<kAppCount;++i) {
      if (mask & appBit(kAppEntries[i].id)) continue;
      assert(appIndexForVisibleIndex(mask,visible++) == i);
    }
    assert(visibleAppCount(mask)==visible);
    assert(appIndexForVisibleIndex(mask,visible)==-1);
  }
  static_assert(static_cast<uint8_t>(AppId::Gomoku)==3);
  static_assert(static_cast<uint8_t>(AppId::Sokoban)==11);
  static_assert(static_cast<uint8_t>(AppId::Count)==23);
}
'''
        program = program.replace('TITLES', ','.join(titles)).replace('ICONS', ','.join(icons))
        program = program.replace('ROUTES', ' '.join(f'void {route}() {{}}' for route in routes))
        program = program.replace('CATALOG', catalog)
        with tempfile.TemporaryDirectory(prefix='sam-app-profile-') as directory:
            cpp = Path(directory) / 'catalog.cpp'
            cpp.write_text(program)
            for product in (False, True):
                for chinese in (False, True):
                    with self.subTest(product=product, chinese=chinese):
                        binary = Path(directory) / f'catalog-{product}-{chinese}'
                        flags = (['-DSAMOS_LEGACY_PRODUCT=1'] if product else [])
                        flags += ['-DENABLE_CHINESE_VERSION=1'] if chinese else []
                        subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror',
                                        '-I' + str(ROOT / 'src'), *flags, str(cpp), '-o', str(binary)], check=True)
                        subprocess.run([str(binary)], check=True)

    def test_only_product_builds_exclude_game_sources(self):
        config = configparser.ConfigParser(interpolation=None)
        config.read(ROOT / 'platformio.ini')
        excludes = config['samos_legacy_app_profile']['build_src_filter']
        for directory in DIRECTORIES:
            self.assertIn(f'-<activities/apps/{directory}/>', excludes)
        self.assertNotIn('gomoku', excludes)
        for environment in ('env:samos_legacy_readpico', 'env:simulator_samos'):
            self.assertIn('${samos_legacy_app_profile.build_src_filter}', config[environment]['build_src_filter'])
            self.assertIn('-DSAMOS_LEGACY_PRODUCT=1', config[environment]['build_flags'])
        self.assertIn('${env:simulator.build_src_filter}', config['env:simulator_samos']['build_src_filter'])
        for environment in ('env:readpico', 'env:simulator_readpico', 'base', 'env:simulator'):
            self.assertNotIn('samos_legacy_app_profile', str(dict(config[environment])))


if __name__ == '__main__':
    unittest.main()
