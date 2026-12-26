"""SamOS v3.50 library list (default/width/format badges) and cover retry."""
import re
import unittest
from pathlib import Path

from test_reading_ui_regressions import method, run_cpp

ROOT = Path(__file__).resolve().parents[2]


class SamLibraryCoverTest(unittest.TestCase):
    def test_list_is_default_and_rows_run_full_width_with_format_badges(self):
        settings_h = (ROOT / 'src/CrossPointSettings.h').read_text()
        self.assertIn('#ifdef SAMOS_LEGACY_PRODUCT\n  // SamOS library', settings_h)
        self.assertIn('uint8_t inxLibraryLayout = static_cast<uint8_t>(InxItemLayout::List);', settings_h)

        library = (ROOT / 'src/activities/library/LibraryListActivity.cpp').read_text()
        shelf = method(library, 'void LibraryListActivity::buildSamShelf(')
        self.assertIn('const int16_t sideInset = listMode ? static_cast<int16_t>(6) : theme.spaceLg;', shelf)
        rows = method(library, 'void LibraryListActivity::buildRows(')
        self.assertIn('props.sidePadding = 6;', rows)
        self.assertIn('props.valueInset = 8;', rows)
        self.assertIn('item.icon = formatBadgeFor(path);', rows)
        # The value column carries progress only; the format is the badge.
        self.assertIn('tr(STR_SAM_LEGACY_READ_PROGRESS)', rows)
        self.assertIn('tr(STR_SAM_READ_UNREAD)', rows)
        self.assertNotIn('STR_SAM_BOOK_PROGRESS', rows)
        for letter in 'ETMX':
            bits = re.search(r'kFormatBadge%sBits\[\] = \{(.*?)\};' % letter, library, re.S).group(1)
            self.assertEqual(len(re.findall(r'0x[0-9A-F]{2}', bits)), 128, letter)  # 32x32 Mask1

    def test_cover_failure_marker_expires_and_legacy_marker_retries(self):
        epub = (ROOT / 'lib/Epub/Epub.cpp').read_text()
        start = epub.index('// Versioned failure marker')
        end = epub.index('\n}\n', epub.index('void clearCoverFailureMarker', start)) + 3
        marker = epub[start:end]
        run_cpp(r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
struct HalFile {
  std::string* data = nullptr;
  size_t pos = 0;
  int read(uint8_t* buf, size_t size) {
    if (!data || pos >= data->size()) return 0;
    const size_t take = std::min(size, data->size() - pos);
    std::memcpy(buf, data->data() + pos, take);
    pos += take;
    return static_cast<int>(take);
  }
  size_t write(const uint8_t* buf, size_t size) {
    if (!data) return 0;
    data->assign(reinterpret_cast<const char*>(buf), size);
    return size;
  }
};
struct StorageStub {
  std::map<std::string, std::string> files;
  bool openFileForRead(const char*, const std::string& path, HalFile& file) {
    auto it = files.find(path);
    if (it == files.end()) return false;
    file.data = &it->second;
    file.pos = 0;
    return true;
  }
  bool openFileForWrite(const char*, const std::string& path, HalFile& file) {
    file.data = &files[path];
    file.data->clear();
    file.pos = 0;
    return true;
  }
  bool remove(const char* path) { return files.erase(path) > 0; }
} Storage;
struct HalClockStub {
  bool valid = true;
  long long now = 1700000000LL;
  bool hasValidTime() const { return valid; }
  long long nowUtc() const { return now; }
} halClock;
MARKER
int main() {
  const std::string thumb = "/.crosspoint/epub_1/thumb_200.bmp";
  // Legacy terminal marker: ignored, so the upgrade retries once.
  Storage.files[thumb + ".failv2"] = "";
  assert(!coverFailureMarked(thumb));
  // No-cover failure: honoured for 7 days, then retries.
  writeCoverFailureMarker(thumb, false);
  assert(Storage.files.count(thumb + ".failv2") == 0);
  assert(coverFailureMarked(thumb));
  halClock.now += 6LL * 24 * 3600;
  assert(coverFailureMarked(thumb));
  halClock.now += 2LL * 24 * 3600;
  assert(!coverFailureMarked(thumb));
  // Conversion failure: shorter 1-day retry.
  writeCoverFailureMarker(thumb, true);
  assert(coverFailureMarked(thumb));
  halClock.now += 2LL * 24 * 3600;
  assert(!coverFailureMarked(thumb));
  // Clock unset: marker honoured (no re-parse loop), expires once set.
  halClock.valid = false;
  writeCoverFailureMarker(thumb, false);
  assert(coverFailureMarked(thumb));
  halClock.valid = true;
  assert(!coverFailureMarked(thumb));
  // Success clears both marker generations.
  Storage.files[thumb + ".failv2"] = "";
  clearCoverFailureMarker(thumb);
  assert(Storage.files.empty());
}
'''.replace('MARKER', marker))

    def test_home_derives_cover_path_and_opf_wrapper_fallbacks_exist(self):
        home = (ROOT / 'src/activities/home/InxRecentActivity.cpp').read_text()
        self.assertIn('BookCoverLoader::thumbTemplatePath(book.path)', home)
        self.assertIn('RECENT_BOOKS.updateBook(book.path, book.title, book.author, templatePath);', home)
        loader = (ROOT / 'src/util/BookCoverLoader.cpp').read_text()
        self.assertIn('std::string thumbTemplatePath(const std::string& bookPath)', loader)
        parser = (ROOT / 'lib/Epub/Epub/parsers/ContentOpfParser.cpp').read_text()
        self.assertIn('metaCoverPageHref = href;', parser)
        self.assertIn('metaCoverDirectHref', parser)
        epub = (ROOT / 'lib/Epub/Epub.cpp').read_text()
        self.assertIn('firstImageHrefInPage(*this, opfParser.metaCoverPageHref)', epub)
        self.assertIn('bookMetadata.coverItemHref = opfParser.metaCoverDirectHref;', epub)


if __name__ == '__main__':
    unittest.main()
