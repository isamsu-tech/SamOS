#ifdef SAMOS_PRODUCT
#include "SamProgressSync.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <Logging.h>
#include <MD5Builder.h>
#include <Memory.h>
#include <SecureHttpClient.h>
#include <Txt.h>
#include <Xtc.h>
#include <time.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "RecentBooksStore.h"
#include "SamMoonPo.h"
#include "SamWebDavStore.h"
#include "activities/reader/ProgressFile.h"
#include "network/WifiPowerSaveGuard.h"

namespace sam::progress_sync {
namespace {

constexpr char kStatePath[] = "/.crosspoint/samos-sync-state.json";
constexpr size_t kMaxBooks = 64;
constexpr size_t kMaxRemoteBytes = 128 * 1024;
constexpr uint32_t kMinValidUnix = 1704067200;  // 2024-01-01; before this the clock is unset
constexpr int kHttpTimeoutMs = 15000;
// Same TLS heap floor as the KOReader sync client: below this a wolfSSL
// handshake is doomed and would only waste tens of seconds.
constexpr uint32_t kMinFreeForTls = 35000;
constexpr uint32_t kMinBlockForTls = 20000;

struct Entry {
  std::string title;
  std::string file;     // basename only; folders differ per device
  std::string chapter;  // current chapter title, may be empty
  int percentX100 = 0;  // 0..10000
  int spine = -1;
  int spineCount = 0;
  int page = 0;
  int totalPages = 0;
  uint32_t updatedAt = 0;
  std::string localPath;  // local entries only; never serialized
  bool fromRemote = false;
  int tocIndex = -1;      // local entries only; Moon+ write-back chapter
  bool fromMoon = false;  // position came from Moon+ Reader (靜讀天下)
  int moonChapter = -1;   // Moon+ chapter index, -1 when unknown
  // Moon+ locator details (see SamMoonPo.h): the stamp is the Moon+
  // install id, NOT a timestamp -- recency is the .po file's WebDAV
  // modification time, carried in updatedAt.
  moon_po::Position moonPos;
  bool hasVisibleOffset = false;  // local entries: progress.bin carried one
  uint32_t visibleOffset = 0;     // visible-text offset within the spine
  // Same-place percent pair (local estimate vs Moon+ percent) learned
  // at the last verified transfer; see moon_po::Calibration. Carried
  // in the sync state, attached to local entries in syncNow, and
  // updated only on a verified import/write -- never on same-place,
  // so sub-epsilon segments accumulate against it instead of being
  // absorbed into the drift.
  moon_po::Calibration moonCalibration;
};

uint32_t nowUnix() {
  const time_t now = time(nullptr);
  return now >= static_cast<time_t>(kMinValidUnix) ? static_cast<uint32_t>(now) : 0;
}

std::string trimLower(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (const unsigned char c : in) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    out.push_back(static_cast<char>(std::tolower(c)));
  }
  return out;
}

// Cross-device identity: title first (the same book may be renamed), file
// name as the fallback when a book carries no title metadata.
std::string keyOf(const Entry& entry) {
  const std::string title = trimLower(entry.title);
  return title.empty() ? trimLower(entry.file) : title;
}

std::string basenameOf(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

// progress.bin's FAT modification time as Unix seconds (local time), 0 when
// the card carries no usable stamp.
uint32_t fatTimeToUnix(const uint32_t packed) {
  if (packed == 0) return 0;
  const uint16_t date = static_cast<uint16_t>(packed >> 16);
  const uint16_t time = static_cast<uint16_t>(packed & 0xFFFF);
  std::tm local{};
  local.tm_year = ((date >> 9) & 0x7F) + 1980 - 1900;
  local.tm_mon = ((date >> 5) & 0x0F) - 1;
  local.tm_mday = date & 0x1F;
  local.tm_hour = (time >> 11) & 0x1F;
  local.tm_min = (time >> 5) & 0x3F;
  local.tm_sec = (time & 0x1F) * 2;
  if (local.tm_mon < 0 || local.tm_mon > 11 || local.tm_mday < 1 || local.tm_mday > 31 || local.tm_hour > 23 ||
      local.tm_min > 59 || local.tm_sec > 59) {
    return 0;
  }
  const time_t unix = mktime(&local);
  return unix >= static_cast<time_t>(kMinValidUnix) ? static_cast<uint32_t>(unix) : 0;
}

// --- sidecar state -----------------------------------------------------------
// progress.bin has no timestamp, so the last synced snapshot per book lives
// here. A book whose position still matches the snapshot keeps its old
// updatedAt; a moved book takes progress.bin's modification time.

struct State {
  uint32_t lastSyncAt = 0;
  std::vector<Entry> books;  // title/file/percentX100/spine/page/updatedAt only
};

State loadState() {
  State state;
  JsonDocument doc;
  if (!PersistableStoreBase::readDocFromFile(kStatePath, doc)) return state;
  state.lastSyncAt = doc["lastSyncAt"] | 0u;
  for (const JsonObjectConst book : doc["books"].as<JsonArrayConst>()) {
    if (state.books.size() >= kMaxBooks) break;
    Entry entry;
    entry.title = book["title"] | "";
    entry.file = book["file"] | "";
    entry.percentX100 = book["percentX100"] | 0;
    entry.spine = book["spine"] | -1;
    entry.spineCount = book["spineCount"] | 0;  // 0 in pre-v3.10 state: layout unknown
    entry.page = book["page"] | 0;
    entry.updatedAt = book["updatedAt"] | 0u;
    // Visible offset identity, so a not-yet-opened applied position
    // keeps the snapshot's honest percent (see collectLocal).
    entry.hasVisibleOffset = book["hasVisibleOffset"] | false;
    entry.visibleOffset = book["visibleOffset"] | 0u;
    // Calibration pair; absent in <= v3.12 state = uncalibrated.
    entry.moonCalibration.baseLocalPercentX100 = book["moonBaseLocalPercent"] | -1;
    entry.moonCalibration.baseMoonPercentX100 = book["moonBaseMoonPercent"] | -1;
    state.books.push_back(std::move(entry));
  }
  return state;
}

bool saveState(const State& state) {
  JsonDocument doc;
  doc["lastSyncAt"] = state.lastSyncAt;
  JsonArray books = doc["books"].to<JsonArray>();
  for (const Entry& entry : state.books) {
    JsonObject book = books.add<JsonObject>();
    book["title"] = entry.title;
    book["file"] = entry.file;
    book["percentX100"] = entry.percentX100;
    book["spine"] = entry.spine;
    book["spineCount"] = entry.spineCount;
    book["page"] = entry.page;
    book["updatedAt"] = entry.updatedAt;
    book["hasVisibleOffset"] = entry.hasVisibleOffset;
    book["visibleOffset"] = entry.visibleOffset;
    book["moonBaseLocalPercent"] = entry.moonCalibration.baseLocalPercentX100;
    book["moonBaseMoonPercent"] = entry.moonCalibration.baseMoonPercentX100;
  }
  return PersistableStoreBase::writeDocToFile(kStatePath, doc);
}

const Entry* findByKey(const std::vector<Entry>& entries, const std::string& key) {
  for (const Entry& entry : entries) {
    if (keyOf(entry) == key) return &entry;
  }
  return nullptr;
}

// Snapshot lookup: title key first, file basename as fallback. The
// title a book carries can differ between the recent-books list, the
// EPUB metadata, a SamOS progress.json entry, and the state file;
// losing the snapshot over a title mismatch resets the progress.json
// timestamp to first-sight rules.
const Entry* findSnapshot(const std::vector<Entry>& entries, const Entry& entry) {
  if (const Entry* byKey = findByKey(entries, keyOf(entry))) return byKey;
  const std::string file = trimLower(entry.file);
  if (file.empty()) return nullptr;
  for (const Entry& candidate : entries) {
    if (trimLower(candidate.file) == file) return &candidate;
  }
  return nullptr;
}

// Timestamp for a freshly collected local entry. Only the SamOS
// progress.json merge compares timestamps; the Moon+ decision is
// position-based (moon_po::decideSync) and never consults this. A book
// still at the snapshot place keeps the snapshot timestamp, because
// opening it / repaginating / menu-save rewrites progress.bin with a
// fresh time that must not outrank another SamOS device's real reading.
uint32_t localUpdatedAt(const Entry& entry, const uint32_t progressMtime, const State& state) {
  const Entry* known = findSnapshot(state.books, entry);
  if (known && known->spine == entry.spine &&
      std::abs(entry.percentX100 - known->percentX100) <= moon_po::kSamePlaceEpsilonX100) {
    return known->updatedAt;  // unmoved since the last sync
  }
  if (progressMtime != 0) return progressMtime;
  if (known) return std::max(known->updatedAt, nowUnix());
  return 0;  // first sight, no stamp: oldest, so a remote entry wins
}

// --- local collection --------------------------------------------------------

bool readProgressBin(const std::string& cachePath, uint8_t* data, const size_t capacity, size_t& size,
                     uint32_t& mtime) {
  HalFile file;
  if (!Storage.openFileForRead("SYNC", cachePath + "/progress.bin", file)) return false;
  mtime = fatTimeToUnix(file.modificationTime());
  const int read = file.read(data, capacity);
  if (read <= 0) return false;
  size = static_cast<size_t>(read);
  return true;
}

std::vector<Entry> collectLocal(const State& state) {
  std::vector<Entry> entries;
  for (const RecentBook& book : RECENT_BOOKS.getBooks()) {
    if (entries.size() >= kMaxBooks) break;
    if (book.path.empty() || !Storage.exists(book.path.c_str())) continue;
    Entry entry;
    entry.title = book.title;
    entry.file = basenameOf(book.path);
    entry.localPath = book.path;
    uint8_t data[10]{};
    size_t size = 0;
    uint32_t mtime = 0;

    if (FsHelpers::hasReflowableBookExtension(book.path)) {
      // Metadata only, never build caches for a sync (BookProgress pattern).
      auto epub = makeUniqueNoThrow<Epub>(book.path, "/.crosspoint");
      if (!epub || !epub->load(false, true)) continue;
      if (!readProgressBin(epub->getCachePath(), data, sizeof(data), size, mtime)) continue;
      if (size != 4 && size != 6 && size != 10) continue;
      entry.spine = data[0] | (data[1] << 8);
      entry.page = data[2] | (data[3] << 8);
      entry.totalPages = size >= 6 ? data[4] | (data[5] << 8) : 0;
      if (size == 10) {
        entry.hasVisibleOffset = true;
        entry.visibleOffset = static_cast<uint32_t>(data[6]) | (static_cast<uint32_t>(data[7]) << 8) |
                              (static_cast<uint32_t>(data[8]) << 16) | (static_cast<uint32_t>(data[9]) << 24);
      }
      entry.spineCount = epub->getSpineItemsCount();
      if (entry.title.empty()) entry.title = epub->getTitle();
      if (entry.spineCount > 0 && entry.spine >= entry.spineCount) {
        entry.percentX100 = 10000;  // finished marker
      } else if (entry.spineCount > 0 && epub->getBookSize() > 0) {
        const float fraction =
            entry.totalPages > 0 && entry.page != 0xFFFF
                ? std::clamp(static_cast<float>(entry.page) / entry.totalPages, 0.0f, 1.0f)
                : 0.0f;
        entry.percentX100 =
            std::clamp(static_cast<int>(epub->calculateProgress(entry.spine, fraction) * 10000.0f + 0.5f), 0, 10000);
        if (entry.totalPages == 0 && entry.hasVisibleOffset && entry.visibleOffset > 0 &&
            !(Txt::isTxtOrMd(book.path) && entry.spineCount == 1)) {
          // Not yet opened since a sync apply wrote (spine, offset)
          // with totalPages 0: the fraction above is 0, so the percent
          // read back degraded to the chapter start. The position is
          // exactly where the snapshot left it when spine and offset
          // still match the snapshot -- keep the snapshot's honest
          // percent instead of manufacturing a backward move.
          const Entry* known = findSnapshot(state.books, entry);
          if (known && known->spine == entry.spine && known->hasVisibleOffset &&
              known->visibleOffset == entry.visibleOffset) {
            entry.percentX100 = known->percentX100;
          }
        }
        const int tocIndex = epub->getTocIndexForSpineIndex(entry.spine);
        entry.tocIndex = tocIndex;
        if (Txt::isTxtOrMd(book.path) && entry.spineCount == 1 && epub->getBookSize() > 0) {
          // Single-spine TXT/MD (pre-v3.6 layout; chapter-spine TXT has one
          // spine per chapter and takes the generic path above). Page/total
          // is 0/0 right after a sync apply wrote a visible offset, which
          // used to read back as 0% -- and a later sync then won the merge
          // with that 0% and wrote chapter 0 back to Moon+ (book start).
          // The visible offset is the real position: map it to a source
          // offset through txt-map.bin for an honest percent.
          bool tocFromOffset = false;
          if (entry.hasVisibleOffset && entry.visibleOffset > 0) {
            Txt txt(book.path, "/.crosspoint");
            HalFile mapping;
            uint32_t sourceOffset = 0;
            if (txt.load() && txt.getFileSize() > 0 && txt.getFileSize() < UINT32_MAX &&
                Storage.openFileForRead("SYNC", epub->getCachePath() + "/txt-map.bin", mapping) &&
                txt_progress::sourceForVisible(mapping, static_cast<uint32_t>(txt.getFileSize()),
                                               entry.visibleOffset, sourceOffset)) {
              entry.percentX100 = std::clamp(
                  static_cast<int>(static_cast<uint64_t>(sourceOffset) * 10000 / txt.getFileSize()), 0, 10000);
            }
            const int byOffset = Txt::tocIndexForPosition(book.path, epub->getCachePath(), entry.visibleOffset);
            if (byOffset >= 0) {
              entry.tocIndex = byOffset;
              tocFromOffset = true;
            }
          }
          if (!tocFromOffset || entry.chapter.empty()) {
            // Current chapter = last TOC entry whose source-offset ratio
            // is not past the reading percent.
            double bestRatio = -1.0;
            for (int i = 0; i < epub->getTocItemsCount(); ++i) {
              const auto toc = epub->getTocItem(i);
              if (toc.anchor.rfind("txt-", 0) != 0) continue;
              const double ratio = std::atof(toc.anchor.c_str() + 4) / static_cast<double>(epub->getBookSize());
              if (ratio * 10000.0 <= entry.percentX100 + 50 && ratio > bestRatio) {
                bestRatio = ratio;
                if (!tocFromOffset) entry.tocIndex = i;
                entry.chapter = toc.title;
              }
            }
          }
        }
        if (entry.chapter.empty() && entry.tocIndex >= 0 && entry.tocIndex < epub->getTocItemsCount()) {
          entry.chapter = epub->getTocItem(entry.tocIndex).title;
        }
      } else {
        continue;
      }
    } else if (FsHelpers::hasXtcExtension(book.path)) {
      auto xtc = makeUniqueNoThrow<Xtc>(book.path, "/.crosspoint");
      if (!xtc || !xtc->load() || xtc->getPageCount() == 0) continue;
      if (!readProgressBin(xtc->getCachePath(), data, 4, size, mtime) || size != 4) continue;
      const uint32_t page = data[0] | (data[1] << 8) | (data[2] << 16) | (static_cast<uint32_t>(data[3]) << 24);
      entry.page = static_cast<int>(std::min<uint32_t>(page, xtc->getPageCount()));
      entry.totalPages = static_cast<int>(xtc->getPageCount());
      entry.percentX100 = std::clamp(static_cast<int>(xtc->calculateProgress(page)) * 100, 0, 10000);
    } else {
      continue;
    }
    entry.updatedAt = localUpdatedAt(entry, mtime, state);
    entries.push_back(std::move(entry));
  }
  return entries;
}

// --- applying a remote winner ------------------------------------------------

// On success `applied` describes the position exactly as collectLocal()
// will read it back next sync (chapter-start percent, written page), so the
// state snapshot matches and the book keeps the remote timestamp instead of
// looking locally-moved and winning the next merge with a degraded page.
bool applyRemote(const Entry& remote, const Entry& local, Entry& applied) {
  applied = remote;
  if (FsHelpers::hasXtcExtension(local.localPath)) {
    auto xtc = makeUniqueNoThrow<Xtc>(local.localPath, "/.crosspoint");
    if (!xtc || !xtc->load() || xtc->getPageCount() == 0) {
      LOG_ERR("SYNC", "Apply %s failed: XTC load", local.file.c_str());
      return false;
    }
    const uint32_t page =
        std::min<uint32_t>(moon_po::targetForPercentX100(remote.percentX100, xtc->getPageCount()),
                           xtc->getPageCount() - 1);
    const uint8_t data[4] = {static_cast<uint8_t>(page), static_cast<uint8_t>(page >> 8),
                             static_cast<uint8_t>(page >> 16), static_cast<uint8_t>(page >> 24)};
    if (!ProgressFile::writeAtomic(xtc->getCachePath(), data, sizeof(data))) {
      LOG_ERR("SYNC", "Apply %s failed: progress write", local.file.c_str());
      return false;
    }
    applied.spine = -1;
    applied.page = static_cast<int>(page);
    applied.percentX100 = std::clamp(static_cast<int>(xtc->calculateProgress(page)) * 100, 0, 10000);
    if (remote.fromMoon) {
      applied.moonCalibration = moon_po::Calibration{applied.percentX100, remote.percentX100};
    }
    return true;
  }

  auto epub = makeUniqueNoThrow<Epub>(local.localPath, "/.crosspoint");
  if (!epub || !epub->load(false, true)) {
    LOG_ERR("SYNC", "Apply %s failed: book load", local.file.c_str());
    return false;
  }
  const int spineCount = epub->getSpineItemsCount();
  if (spineCount <= 0) {
    LOG_ERR("SYNC", "Apply %s failed: spineCount=%d", local.file.c_str(), spineCount);
    return false;
  }

  // Single-spine TXT/MD (pre-v3.6 layout; chapter-spine TXT takes the
  // generic spine path below): a percent-only remote position (Moon+, or
  // a SamOS entry whose spine layout differs) must land by chapter, not
  // at page 0 of the book. Pick the TOC chapter whose source-offset ratio
  // is the largest one not past the remote percent, resolve it to a
  // visible offset, and write the 10-byte progress the reader restores.
  if (Txt::isTxtOrMd(local.localPath) && spineCount == 1 && remote.percentX100 < 10000 &&
      !(remote.spine >= 0 && remote.spineCount == spineCount && remote.totalPages > 0)) {
    const size_t bookSize = epub->getBookSize();
    std::string bestAnchor;
    double bestRatio = -1.0;
    for (int i = 0; i < epub->getTocItemsCount(); ++i) {
      const auto toc = epub->getTocItem(i);
      if (toc.anchor.rfind("txt-", 0) != 0 || bookSize == 0) continue;
      const double ratio = std::atof(toc.anchor.c_str() + 4) / static_cast<double>(bookSize);
      if (ratio * 10000.0 <= remote.percentX100 + 50 && ratio > bestRatio) {
        bestRatio = ratio;
        bestAnchor = toc.anchor;
      }
    }
    uint32_t visibleOffset = 0;
    if (!bestAnchor.empty() &&
        Txt::resolveChapterPosition(local.localPath, epub->getCachePath(), bestAnchor, visibleOffset)) {
      // Moon+'s offset is characters into the chapter; SamOS visible
      // offsets count the same text, so land inside the chapter instead
      // of always at its first page.
      if (remote.fromMoon && remote.moonPos.compact) {
        // Real TXT sample: Moon+ chapter is 0 and the offset counts
        // characters from the start of the whole book, not the
        // chapter. Decide by offset plausibility, not the chapter
        // value: a poisoned chapter (1492) with a whole-book offset
        // still lands by offset; a poisoned small offset (698)
        // lands at the percent-chosen chapter start plus that much.
        const uint64_t implied =
            moon_po::totalCharsFromMoon(remote.moonPos.offset, remote.percentX100);
        const bool wholeBookOffset =
            implied > 0 && implied >= bookSize / 6 && implied <= bookSize;
        visibleOffset = wholeBookOffset ? remote.moonPos.offset
                                        : visibleOffset + remote.moonPos.offset;
      }
      const uint8_t data[10] = {0, 0, 0, 0, 0, 0, static_cast<uint8_t>(visibleOffset),
                                static_cast<uint8_t>(visibleOffset >> 8), static_cast<uint8_t>(visibleOffset >> 16),
                                static_cast<uint8_t>(visibleOffset >> 24)};
      if (!ProgressFile::writeAtomic(epub->getCachePath(), data, sizeof(data))) {
        LOG_ERR("SYNC", "Apply %s failed: progress write (single-spine TXT)", local.file.c_str());
        return false;
      }
      applied.spine = 0;
      applied.page = 0;
      applied.percentX100 = remote.percentX100;
      applied.hasVisibleOffset = true;
      applied.visibleOffset = visibleOffset;
      return true;
    }
    // No resolvable chapter (no TOC): fall through to the spine logic.
  }

  int spine = -1;
  int page = 0;
  bool useMoonOffset = false;
  uint32_t moonWholeBookInSpineOffset = 0;
  bool hasMoonWholeBookOffset = false;
  const uint32_t bookSize = static_cast<uint32_t>(epub->getBookSize());
  const bool isTxt = Txt::isTxtOrMd(local.localPath);
  // TXT whole-book model (real .po sample): chapter 0, offset is the
  // character count from book start, however deep into the book the
  // phone is. This must be decided FIRST and exclusively: the old code
  // computed this landing and then fell into the Moon+ chapter branch
  // below, which treated chapter 0 as the first chapter, rejected it
  // against the percent, cleared the spine, and landed by a percent
  // fallback whose 32-bit target overflowed -- phone at chapter 1510,
  // reader opened near chapter 46.
  // Shape by .po filename / local book type, not by content: a
  // .txt.po poisoned with a chapter number (v3.15 wrote 1492) is
  // still whole-book; its chapter value is ignored and the landing
  // comes from percent/offset. An .epub.po keeps the chapter model.
  const bool wholeBookTxt = spineCount > 1 && remote.fromMoon &&
                            moon_po::isWholeBookTxtShape(remote.file, isTxt, remote.moonPos) &&
                            remote.percentX100 < 10000 && bookSize > 0;
  if (remote.percentX100 >= 10000) {
    spine = spineCount;  // finished marker (BookProgress reads this as 100%)
  } else if (wholeBookTxt) {
    // Pick the spine by percent (64-bit target; see SamMoonPo.h), then
    // convert the whole-book offset to in-spine using the total
    // character count implied by Moon+'s own offset/percent pair.
    spine = moon_po::spineIndexForPercent(spineCount, remote.percentX100, bookSize, [&](const int i) {
      return static_cast<uint32_t>(epub->getCumulativeSpineItemSize(i));
    });
    if (spine < 0) {
      LOG_ERR("SYNC", "Apply %s failed: no spine for percent=%d bookSize=%u", local.file.c_str(),
              remote.percentX100, static_cast<unsigned>(bookSize));
      return false;
    }
    const uint32_t spineStartBytes =
        spine == 0 ? 0 : static_cast<uint32_t>(epub->getCumulativeSpineItemSize(spine - 1));
    // A poisoned offset (698 at 49.99%) must not set the landing:
    // when the offset/percent pair implies an implausible total for
    // this book, synthesize the offset from percent and the
    // estimated total instead.
    const uint64_t totalChars = moon_po::wholeBookTotalChars(remote.moonPos, bookSize, 0);
    const uint32_t saneOffset = moon_po::wholeBookWrittenOffset(totalChars, remote.percentX100);
    const uint32_t effectiveOffset =
        moon_po::totalCharsFromMoon(remote.moonPos.offset, remote.percentX100) == totalChars
            ? remote.moonPos.offset
            : saneOffset;
    moonWholeBookInSpineOffset =
        moon_po::wholeBookInSpineOffset(effectiveOffset, remote.percentX100, spineStartBytes, bookSize);
    hasMoonWholeBookOffset = true;
    useMoonOffset = true;
  } else if (remote.spine >= 0 && remote.spineCount == spineCount && remote.spine < spineCount) {
    // Same spine layout: same chapter, and the same page when both devices
    // paginated this chapter identically (scaled, clamped, otherwise).
    spine = remote.spine;
    if (local.spine == spine && remote.totalPages > 0 && local.totalPages > 0) {
      page = std::clamp(remote.page * local.totalPages / remote.totalPages, 0, local.totalPages - 1);
    }
  } else if (remote.fromMoon && remote.moonChapter >= 0 && bookSize > 0) {
    // Moon+ chapter numbering is its own (spine files split at TOC
    // anchors for EPUB, detected chapters for TXT -- SamOS TXT TOC also
    // has a synthetic title entry first, and a preface spine before the
    // first chapter). Trust a numbering model only when Moon+'s percent
    // actually falls in that chapter's percent range (3-point tolerance
    // for layout-vs-text percent drift), so a different numbering cannot
    // throw the reader to a wrong chapter; otherwise the percent
    // fallback below decides. The principled model is evaluated first
    // and wins ties: at a chapter start the neighbouring chapter's
    // range also touches the percent (distance ~0), and strict-less
    // comparison against the wrong model first kept the wrong chapter.
    const auto spineRangeDistance = [&](const int spineIndex) {
      const int startPct =
          spineIndex == 0
              ? 0
              : moon_po::percentX100Of(static_cast<uint32_t>(epub->getCumulativeSpineItemSize(spineIndex - 1)),
                                       bookSize);
      const int endPct =
          moon_po::percentX100Of(static_cast<uint32_t>(epub->getCumulativeSpineItemSize(spineIndex)), bookSize);
      return moon_po::percentRangeDistance(remote.percentX100, startPct, endPct);
    };
    int bestDistance = 301;
    const auto consider = [&](const int spineIndex, const bool offsetApplies) {
      if (spineIndex < 0 || spineIndex >= spineCount) return;
      const int distance = spineRangeDistance(spineIndex);
      if (distance < bestDistance) {
        bestDistance = distance;
        spine = spineIndex;
        useMoonOffset = offsetApplies && remote.moonPos.compact;
      }
    };
    const int tocIndex = isTxt ? remote.moonChapter + 1 : remote.moonChapter;
    const int tocSpine = tocIndex >= 0 && tocIndex < epub->getTocItemsCount()
                             ? epub->getTocItem(tocIndex).spineIndex
                             : -1;
    if (isTxt) {
      // Chapter-spine TXT: the TOC spine starts at the chapter, so the
      // in-chapter offset applies.
      consider(tocSpine, true);
      consider(remote.moonChapter, true);
    } else {
      consider(remote.moonChapter, true);
      // An EPUB TOC anchor can sit inside a spine, where the offset
      // base is unknown: chapter start only.
      consider(tocSpine, false);
    }
    if (bestDistance > 300) {
      spine = -1;
      useMoonOffset = false;
    }
  }
  if (spine < 0 && !remote.chapter.empty()) {
    const std::string wanted = trimLower(remote.chapter);
    for (int i = 0; i < epub->getTocItemsCount(); ++i) {
      const auto toc = epub->getTocItem(i);
      if (toc.spineIndex >= 0 && toc.spineIndex < spineCount && trimLower(toc.title) == wanted) {
        spine = toc.spineIndex;
        break;
      }
    }
  }
  if (spine < 0) {
    // Percentage fallback: the spine item holding that share of the
    // book (64-bit target; the 32-bit product wrapped and landed in
    // an early chapter of any multi-MB book).
    if (bookSize == 0) {
      LOG_ERR("SYNC", "Apply %s failed: bookSize=0 for percent fallback", local.file.c_str());
      return false;
    }
    spine = moon_po::spineIndexForPercent(spineCount, remote.percentX100, bookSize, [&](const int i) {
      return static_cast<uint32_t>(epub->getCumulativeSpineItemSize(i));
    });
    if (spine < 0) {
      LOG_ERR("SYNC", "Apply %s failed: percent fallback spine<0 percent=%d", local.file.c_str(),
              remote.percentX100);
      return false;
    }
  }
  // totalPages 0: the reader rebuilds pagination for the chapter on open
  // (the KOReader sync apply does the same). With a validated Moon+
  // chapter, also carry its in-chapter character offset as the visible
  // offset so the reader lands on the same page region, not chapter start.
  if (useMoonOffset && spine >= 0 && spine < spineCount) {
    const uint32_t offset = hasMoonWholeBookOffset ? moonWholeBookInSpineOffset : remote.moonPos.offset;
    const uint8_t data[10] = {static_cast<uint8_t>(spine & 0xFF), static_cast<uint8_t>((spine >> 8) & 0xFF),
                              0,                                    0,
                              0,                                    0,
                              static_cast<uint8_t>(offset),        static_cast<uint8_t>(offset >> 8),
                              static_cast<uint8_t>(offset >> 16),  static_cast<uint8_t>(offset >> 24)};
    if (!ProgressFile::writeAtomic(epub->getCachePath(), data, sizeof(data))) {
      LOG_ERR("SYNC", "Apply %s failed: progress write spine=%d offset=%u", local.file.c_str(), spine,
              static_cast<unsigned>(offset));
      return false;
    }
  } else {
    const uint8_t data[6] = {static_cast<uint8_t>(spine & 0xFF), static_cast<uint8_t>((spine >> 8) & 0xFF),
                             static_cast<uint8_t>(page & 0xFF),  static_cast<uint8_t>((page >> 8) & 0xFF),
                             0,                                   0};
    if (!ProgressFile::writeAtomic(epub->getCachePath(), data, sizeof(data))) {
      LOG_ERR("SYNC", "Apply %s failed: progress write spine=%d page=%d", local.file.c_str(), spine, page);
      return false;
    }
  }
  applied.spine = spine;
  applied.page = page;
  applied.hasVisibleOffset = useMoonOffset && spine >= 0 && spine < spineCount;
  applied.visibleOffset =
      applied.hasVisibleOffset ? (hasMoonWholeBookOffset ? moonWholeBookInSpineOffset : remote.moonPos.offset) : 0;
  if (remote.fromMoon && spine >= 0 && bookSize > 0) {
    // Calibration pair for this verified same place: Moon+'s percent
    // vs the local byte-ratio estimate of the place just applied.
    // Whole-book TXT: spine-start byte ratio plus the in-spine
    // character offset (independent of Moon+'s layout percent except
    // for the small in-spine term). Other layouts: the estimate is
    // Moon+'s percent clamped into the applied spine's byte-percent
    // range, which captures the drift that pushes Moon+'s percent
    // outside the chapter it landed in. Single-spine TXT above
    // deliberately leaves the pair invalid (no independent local
    // estimate there), keeping the raw comparison for that layout.
    int localEstimate = remote.percentX100;
    if (spine >= spineCount) {
      localEstimate = 10000;
    } else if (wholeBookTxt) {
      const uint32_t spineStartBytes =
          spine == 0 ? 0 : static_cast<uint32_t>(epub->getCumulativeSpineItemSize(spine - 1));
      localEstimate = moon_po::localEstimatePercentX100(
          spineStartBytes, moonWholeBookInSpineOffset,
          moon_po::wholeBookTotalChars(remote.moonPos, bookSize, 0), bookSize);
    } else {
      const int startPct =
          spine == 0 ? 0
                     : moon_po::percentX100Of(static_cast<uint32_t>(epub->getCumulativeSpineItemSize(spine - 1)),
                                              bookSize);
      const int endPct =
          moon_po::percentX100Of(static_cast<uint32_t>(epub->getCumulativeSpineItemSize(spine)), bookSize);
      localEstimate = std::clamp(remote.percentX100, startPct, endPct);
    }
    applied.moonCalibration = moon_po::Calibration{localEstimate, remote.percentX100};
    LOG_DBG("SYNC", "Moon+ calibration %s baseLocal=%d baseMoon=%d drift=%d", local.file.c_str(), localEstimate,
            remote.percentX100, applied.moonCalibration.driftX100());
  }
  LOG_DBG("SYNC", "Applied remote %s percent=%d moonChapter=%d -> spine=%d offset=%u", local.file.c_str(),
          remote.percentX100, remote.moonChapter, spine, static_cast<unsigned>(applied.visibleOffset));
  // applied.percentX100 stays the REMOTE percent (merged/upload
  // scale); the state snapshot stores the calibration pair's local
  // estimate instead (see syncNow snapshot), because collectLocal's
  // not-yet-opened identity read-back returns the snapshot percent
  // as the local estimate for the calibrated decision.
  applied.percentX100 = spine >= spineCount ? 10000 : std::clamp(remote.percentX100, 0, 10000);
  return true;
}

// --- WebDAV transport ----------------------------------------------------------

struct HttpResult {
  int status = -1;  // <0: transport failure
  std::string body;
  std::string wwwAuthenticate;
  std::string lastModified;  // Last-Modified header, when the server sent one
};

std::string md5Hex(const std::string& in) {
  MD5Builder md5;
  md5.begin();
  md5.add(in.c_str());
  md5.calculate();
  return md5.toString().c_str();
}

// Percent-encode spaces and non-ASCII bytes in the URL the user typed (a
// folder named in Chinese is plausible); leave structure and %XX intact.
std::string encodeUrl(const std::string& url) {
  std::string out;
  out.reserve(url.size());
  char hex[4];
  for (const unsigned char c : url) {
    if (c <= 0x20 || c >= 0x7F) {
      snprintf(hex, sizeof(hex), "%%%02X", c);
      out += hex;
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  return out;
}

std::string urlPath(const std::string& url) {
  const size_t scheme = url.find("://");
  const size_t slash = scheme == std::string::npos ? std::string::npos : url.find('/', scheme + 3);
  return slash == std::string::npos ? "/" : url.substr(slash);
}

std::string challengeParam(const std::string& challenge, const char* name) {
  const std::string needle = std::string(name) + "=";
  size_t pos = challenge.find(needle);
  if (pos == std::string::npos) return {};
  pos += needle.size();
  if (pos < challenge.size() && challenge[pos] == '"') {
    const size_t end = challenge.find('"', pos + 1);
    return end == std::string::npos ? std::string{} : challenge.substr(pos + 1, end - pos - 1);
  }
  const size_t end = challenge.find_first_of(", ", pos);
  return challenge.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
}

// Digest (RFC 7616, MD5) for servers that refuse Basic -- some NAS and
// Apache mod_dav setups. Returns "" when the challenge is not usable.
std::string digestAuthorization(const std::string& challenge, const char* method, const std::string& url) {
  if (challenge.find("Digest") == std::string::npos) return {};
  const std::string algorithm = challengeParam(challenge, "algorithm");
  if (!algorithm.empty() && algorithm != "MD5") return {};  // MD5-sess / SHA-256 unsupported
  const std::string realm = challengeParam(challenge, "realm");
  const std::string nonce = challengeParam(challenge, "nonce");
  const std::string opaque = challengeParam(challenge, "opaque");
  const std::string qop = challengeParam(challenge, "qop");
  if (nonce.empty()) return {};
  const bool useQop = qop.find("auth") != std::string::npos;
  if (!qop.empty() && !useQop) return {};

  const std::string& user = SAM_WEBDAV_STORE.getUsername();
  const std::string uri = urlPath(url);
  const std::string ha1 = md5Hex(user + ":" + realm + ":" + SAM_WEBDAV_STORE.getPassword());
  const std::string ha2 = md5Hex(std::string(method) + ":" + uri);
  char cnonceSeed[32];
  snprintf(cnonceSeed, sizeof(cnonceSeed), "%lu-%08lx", static_cast<unsigned long>(millis()),
           static_cast<unsigned long>(ESP.getEfuseMac() & 0xFFFFFFFF));
  const std::string cnonce = md5Hex(cnonceSeed).substr(0, 16);
  const std::string response = useQop ? md5Hex(ha1 + ":" + nonce + ":00000001:" + cnonce + ":auth:" + ha2)
                                      : md5Hex(ha1 + ":" + nonce + ":" + ha2);

  std::string header = "Digest username=\"" + user + "\", realm=\"" + realm + "\", nonce=\"" + nonce +
                       "\", uri=\"" + uri + "\", response=\"" + response + "\"";
  if (useQop) header += ", qop=auth, nc=00000001, cnonce=\"" + cnonce + "\"";
  if (!opaque.empty()) header += ", opaque=\"" + opaque + "\"";
  return header;
}

HttpResult requestOnce(const char* method, const std::string& url, const std::string& body,
                       const std::string& authorization, const size_t maxBytes = kMaxRemoteBytes,
                       const char* contentType = "application/json") {
  HttpResult result;
  freeink::SecureHttpClient http;
  http.setInsecure();  // same TLS posture as the other sync/download clients
  http.setTimeout(kHttpTimeoutMs);
  http.setUserAgent("SamOS");
  if (!http.begin(url)) return result;
  http.addHeader("Accept", "application/json");
  if (!authorization.empty()) {
    http.addHeader("Authorization", authorization);
  } else {
    http.setBasicAuth(SAM_WEBDAV_STORE.getUsername(), SAM_WEBDAV_STORE.getPassword());
  }
  if (!body.empty()) http.addHeader("Content-Type", contentType);
  if (std::strcmp(method, "PROPFIND") == 0) http.addHeader("Depth", "1");
  if (std::strcmp(method, "GET") == 0) http.setFollowRedirects(3);

  bool tooLarge = false;
  result.status = http.sendRequest(
      method, reinterpret_cast<const uint8_t*>(body.data()), body.size(),
      [&result, &tooLarge, maxBytes](const uint8_t* data, const size_t len) {
        if (result.body.size() + len > maxBytes) {
          tooLarge = true;
          return false;
        }
        result.body.append(reinterpret_cast<const char*>(data), len);
        return true;
      },
      nullptr);
  result.wwwAuthenticate = http.getHeader("www-authenticate");
  result.lastModified = http.getHeader("last-modified");
  http.end();
  if (tooLarge) result.status = -2;
  LOG_DBG("SYNC", "WebDAV %s %s -> %d", method, url.c_str(), result.status);
  return result;
}

HttpResult request(const char* method, const std::string& rawUrl, const std::string& body = {},
                   const size_t maxBytes = kMaxRemoteBytes, const char* contentType = "application/json") {
  const std::string url = encodeUrl(rawUrl);
  HttpResult result = requestOnce(method, url, body, "", maxBytes, contentType);
  if (result.status == 401 && !result.wwwAuthenticate.empty()) {
    const std::string authorization = digestAuthorization(result.wwwAuthenticate, method, url);
    if (!authorization.empty()) result = requestOnce(method, url, body, authorization, maxBytes, contentType);
  }
  return result;
}

bool heapTooLowForTls(const std::string& url) {
  if (url.rfind("https://", 0) != 0) return false;
  const auto heap = HalMemory::getDefaultHeap();
  return heap.freeBytes < kMinFreeForTls || heap.largestBlockBytes < kMinBlockForTls;
}

// --- remote file ---------------------------------------------------------------

bool parseRemote(const std::string& body, std::vector<Entry>& entries) {
  JsonDocument doc;
  if (deserializeJson(doc, body)) return false;
  const JsonArrayConst books = doc["books"].as<JsonArrayConst>();
  if (books.isNull()) return false;
  for (const JsonObjectConst book : books) {
    if (entries.size() >= kMaxBooks) break;
    Entry entry;
    entry.title = book["title"] | "";
    entry.file = book["file"] | "";
    entry.chapter = book["chapter"] | "";
    entry.percentX100 = std::clamp(static_cast<int>((book["percent"] | 0.0f) * 100.0f + 0.5f), 0, 10000);
    entry.spine = book["spine"] | -1;
    entry.spineCount = book["spineCount"] | 0;
    entry.page = std::max(0, book["page"] | 0);
    entry.totalPages = std::max(0, book["totalPages"] | 0);
    entry.updatedAt = book["updatedAt"] | 0u;
    entry.fromRemote = true;
    if (!entry.title.empty() || !entry.file.empty()) entries.push_back(std::move(entry));
  }
  return true;
}


// --- Moon+ Reader (靜讀天下) interop -----------------------------------------
// Moon+ syncs reading positions as cache sidecars on the same WebDAV
// account: /Apps/Books/.Moon+/Cache/<book file>.po (developer privacy page:
// positions/bookmarks sync via "/Apps/Books/.Moon+"). The .po body is a
// compact locator "stamp*chapter@sub#charOffset:percent%" (see SamMoonPo.h
// for the field meanings; the stamp is the Moon+ install id, NOT a save
// time -- v3.5 treated it as one, so Moon+ positions always looked old
// and never applied, and write-back replaced it, so Moon+ discarded the
// written position and stayed at the book start). Recency is the .po
// file's WebDAV modification time. SamOS reads the position per matched
// book and, when the reader position is furthest (moon_po::decideSync),
// writes it back into the existing .po -- it never creates a .po (the
// filename/author form is Moon+'s to
// choose) and never touches .an annotations.

constexpr char kMoonCachePath[] = "/Apps/Books/.Moon+/Cache/";

std::string urlDecode(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '%' && i + 2 < in.size() && std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
      out.push_back(static_cast<char>(std::strtol(in.substr(i + 1, 2).c_str(), nullptr, 16)));
      i += 2;
    } else {
      out.push_back(in[i]);
    }
  }
  return out;
}

std::string stripBookExt(const std::string& name) {
  static const char* kExts[] = {".epub", ".txt", ".md", ".mobi", ".azw3", ".pdf", ".cbz"};
  const std::string lower = trimLower(name);
  for (const char* ext : kExts) {
    const size_t len = std::strlen(ext);
    if (lower.size() > len && lower.compare(lower.size() - len, len, ext) == 0) {
      return name.substr(0, name.size() - len);
    }
  }
  return name;
}

// Does this .po filename ("Title - Author.epub.po" or "<book file>.po")
// belong to the local book? Title/file-stem equality, whitespace/case
// insensitive -- the same-book rule the user asked for.
bool moonFileMatches(const std::string& poName, const Entry& local) {
  std::string base = poName;
  if (base.size() > 3 && trimLower(base.substr(base.size() - 3)) == ".po") base.resize(base.size() - 3);
  if (trimLower(base) == trimLower(local.file)) return true;
  const std::string stem = stripBookExt(base);
  const std::string localStem = stripBookExt(local.file);
  if (trimLower(stem) == trimLower(localStem)) return true;
  if (!local.title.empty() && trimLower(stem) == trimLower(local.title)) return true;
  const size_t dash = stem.find(" - ");
  if (dash != std::string::npos && !local.title.empty() &&
      trimLower(stem.substr(0, dash)) == trimLower(local.title)) {
    return true;
  }
  return false;
}

// Parse a .po body into an Entry. `fileMtime` is the WebDAV modification
// time of the .po file -- the position's recency. The body's first field
// is the Moon+ install stamp and must never be used as a time.
bool parseMoonPo(const std::string& body, const uint32_t fileMtime, Entry& entry) {
  moon_po::Position pos;
  if (!moon_po::parse(body, pos)) return false;
  entry.moonPos = pos;
  entry.percentX100 = pos.percentX100;
  entry.moonChapter = pos.chapter;
  entry.fromMoon = true;
  entry.fromRemote = true;
  entry.spine = -1;
  entry.spineCount = 0;
  entry.page = 0;
  entry.totalPages = 0;
  entry.chapter.clear();
  entry.updatedAt = fileMtime >= kMinValidUnix ? fileMtime : 0;
  return true;
}

struct MoonFile {
  std::string name;       // .po filename as listed (decoded)
  std::string url;        // href URL exactly as the server listed it
  std::string fallbackUrl;  // reconstructed folder + decoded name URL
  uint32_t mtime = 0;     // WebDAV getlastmodified from the PROPFIND listing
  Entry entry;            // parsed position (valid only when fetched)
  bool fetched = false;
};

// List the Moon+ cache folder and fetch only the .po files that match a
// local book. Any failure (no Moon+ folder, auth, network) is non-fatal:
// SamOS-to-SamOS sync still proceeds.
std::vector<MoonFile> fetchMoonPositions(const std::vector<Entry>& local) {
  std::vector<MoonFile> files;
  const std::string folderUrl = SAM_WEBDAV_STORE.baseUrl() + kMoonCachePath;
  const HttpResult listing = request("PROPFIND", folderUrl, "", 512 * 1024);
  LOG_DBG("SYNC", "Moon+ PROPFIND -> %d", listing.status);
  if (listing.status != 207 && listing.status != 200) return files;
  // Walk response by response so each href pairs with its own
  // getlastmodified (the position's recency; the .po stamp is not a time).
  size_t pos = 0;
  while (pos < listing.body.size()) {
    const size_t respOpen = listing.body.find("response>", pos);
    if (respOpen == std::string::npos) break;
    const size_t respClose = listing.body.find("response>", respOpen + 9);
    const size_t chunkEnd = respClose == std::string::npos ? listing.body.size() : respClose;
    const std::string chunk = listing.body.substr(respOpen, chunkEnd - respOpen);
    pos = chunkEnd;
    const std::string rawHref = moon_po::xmlElementText(chunk, "href");
    const std::string href = urlDecode(rawHref);
    const std::string name = basenameOf(href);
    if (name.size() <= 3 || trimLower(name.substr(name.size() - 3)) != ".po") continue;
    bool wanted = false;
    for (const Entry& entry : local) {
      if (moonFileMatches(name, entry)) {
        wanted = true;
        break;
      }
    }
    if (!wanted) {
      // A .po that matches no local book blocks both directions for
      // that book; name it in the log so a title/filename mismatch is
      // determinable instead of silent.
      LOG_DBG("SYNC", "Moon+ %s matches no local book, skipped", name.c_str());
      continue;
    }
    if (files.size() >= kMaxBooks) continue;
    MoonFile file;
    file.name = name;
    file.fallbackUrl = folderUrl + name;
    // GET and PUT both go to the href the server listed (canonical
    // spelling); the reconstructed URL is only a fallback. See
    // moon_po::davUrlForHref for why reconstruction alone could read
    // fine (GET follows redirects) yet write nowhere (PUT does not).
    file.url = moon_po::davUrlForHref(SAM_WEBDAV_STORE.baseUrl(), rawHref, folderUrl, file.fallbackUrl);
    file.mtime = moon_po::parseHttpDate(moon_po::xmlElementText(chunk, "getlastmodified"));
    files.push_back(std::move(file));
  }
  LOG_DBG("SYNC", "Moon+ matched %u .po file(s) of %u local book(s)", static_cast<unsigned>(files.size()),
          static_cast<unsigned>(local.size()));
  for (MoonFile& file : files) {
    HttpResult get = request("GET", file.url);
    if (get.status != 200 && file.url != file.fallbackUrl) {
      LOG_DBG("SYNC", "Moon+ GET %s (href) -> %d, retrying reconstructed URL", file.name.c_str(), get.status);
      get = request("GET", file.fallbackUrl);
    }
    if (get.status != 200) {
      LOG_DBG("SYNC", "Moon+ GET %s -> %d, skipped", file.name.c_str(), get.status);
      continue;
    }
    // Fall back to the GET's Last-Modified when the listing carried no
    // usable date (some servers omit getlastmodified in PROPFIND).
    const uint32_t mtime = file.mtime != 0 ? file.mtime : moon_po::parseHttpDate(get.lastModified);
    if (parseMoonPo(get.body, mtime, file.entry)) {
      file.fetched = true;
      // Carry the .po filename: shape decisions (whole-book TXT vs
      // chapter model) follow the filename, not the possibly
      // poisoned content (see moon_po::isWholeBookTxtShape).
      file.entry.file = file.name;
      LOG_DBG("SYNC", "Moon+ %s percent=%d chapter=%d offset=%u mtime=%u href=%s body=%s", file.name.c_str(),
              file.entry.percentX100, file.entry.moonChapter, static_cast<unsigned>(file.entry.moonPos.offset),
              static_cast<unsigned>(file.entry.updatedAt), urlPath(file.url).c_str(), get.body.c_str());
    } else {
      LOG_DBG("SYNC", "Moon+ %s body not a parseable .po (%u bytes), skipped", file.name.c_str(),
              static_cast<unsigned>(get.body.size()));
    }
  }
  return files;
}

// Percent range [start, end] (x100) of a spine item, for validating a
// chapter-numbering model against Moon+'s own percent.
bool spinePercentRange(Epub& epub, const int spineIndex, int& startX100, int& endX100) {
  const uint32_t bookSize = static_cast<uint32_t>(epub.getBookSize());
  if (bookSize == 0 || spineIndex < 0 || spineIndex >= epub.getSpineItemsCount()) return false;
  // 64-bit percent math: cumulative * 10000 in 32-bit size_t wrapped
  // for any spine past ~429 KB, so validation rejected every chapter
  // model in a large book and write-back silently never happened.
  startX100 = spineIndex == 0
                  ? 0
                  : moon_po::percentX100Of(static_cast<uint32_t>(epub.getCumulativeSpineItemSize(spineIndex - 1)),
                                           bookSize);
  endX100 = moon_po::percentX100Of(static_cast<uint32_t>(epub.getCumulativeSpineItemSize(spineIndex)), bookSize);
  return true;
}

// PUT one .po body and read it back. The href URL goes first, the
// reconstructed URL second (see MoonFile::url); a 2xx PUT whose
// read-back does not carry the written chapter/offset/percent is a
// failure, not a success -- v3.11 trusted the PUT status alone and
// reported sync success even when the phone's file never changed, so
// there was no signal to retry from. Percent tolerance covers the
// one-decimal serialize rounding. Returns the last HTTP status;
// `verified` is true only when the read-back matches.
//
// v3.14 cross-check: a verified href write is then read through the
// RECONSTRUCTED URL as well. Reading back the same URL that was just
// written only proves that URL holds the body; if the href path
// assumption was wrong, the write landed somewhere the phone never
// reads and self-verified anyway. When the reconstructed URL does
// not already carry the written position, PUT it there too and
// verify -- one of the two spellings is the file the phone reads.
int putMoonBody(const MoonFile& file, const std::string& body, const moon_po::Position& pos, bool& verified) {
  verified = false;
  const auto matchesWritten = [&pos](const std::string& text) {
    moon_po::Position back;
    return moon_po::parse(text, back) && back.chapter == pos.chapter && back.offset == pos.offset &&
           std::abs(back.percentX100 - pos.percentX100) <= 5;
  };
  const auto putAndVerify = [&](const std::string& url, const char* via, int& status) {
    const HttpResult put = request("PUT", url, body, kMaxRemoteBytes, "text/plain; charset=utf-8");
    status = put.status;
    LOG_DBG("SYNC", "Moon+ PUT %s via %s path=%s -> %d body=%s", file.name.c_str(), via, urlPath(url).c_str(),
            status, body.c_str());
    if (status < 200 || status >= 300) return false;
    const HttpResult get = request("GET", url);
    if (get.status == 200 && matchesWritten(get.body)) {
      LOG_DBG("SYNC", "Moon+ read-back %s via %s verified body=%s", file.name.c_str(), via, get.body.c_str());
      return true;
    }
    LOG_ERR("SYNC", "Moon+ read-back %s via %s mismatch: GET -> %d body=%s (wrote chapter=%d offset=%u percent=%d)",
            file.name.c_str(), via, get.status, get.body.c_str(), pos.chapter,
            static_cast<unsigned>(pos.offset), pos.percentX100);
    status = get.status == 200 ? -3 : get.status;
    return false;
  };

  int status = -1;
  if (!file.url.empty() && putAndVerify(file.url, "href", status)) {
    if (file.fallbackUrl.empty() || file.fallbackUrl == file.url) {
      verified = true;
      return status;
    }
    const HttpResult cross = request("GET", file.fallbackUrl);
    if (cross.status == 200 && matchesWritten(cross.body)) {
      LOG_DBG("SYNC", "Moon+ cross-check %s via reconstructed path=%s verified body=%s", file.name.c_str(),
              urlPath(file.fallbackUrl).c_str(), cross.body.c_str());
      verified = true;
      return status;
    }
    LOG_ERR("SYNC",
            "Moon+ cross-check %s via reconstructed path=%s mismatch: GET -> %d body=%s; "
            "href write may have landed on the wrong path, writing reconstructed URL too",
            file.name.c_str(), urlPath(file.fallbackUrl).c_str(), cross.status, cross.body.c_str());
    int crossStatus = -1;
    if (putAndVerify(file.fallbackUrl, "reconstructed-cross", crossStatus)) {
      verified = true;
      return crossStatus;
    }
    return crossStatus;
  }
  if (!file.fallbackUrl.empty() && file.fallbackUrl != file.url) {
    int fallbackStatus = -1;
    if (putAndVerify(file.fallbackUrl, "reconstructed", fallbackStatus)) {
      verified = true;
      return fallbackStatus;
    }
    return fallbackStatus;
  }
  return status;
}

// Why a Moon+ write-back did or did not happen, for the sync result
// screen. v3.13 guard/model skips reported status 0 and stayed
// silent, so a sync that wrote nothing looked identical to one that
// moved the phone; every outcome now has a name the UI can show.
enum class MoonWriteOutcome : uint8_t {
  Written,          // verified by read-back (shape/model validated)
  NotCompact,       // key=value .po: read-only here
  BookLoadFailed,   // local book metadata would not load
  ModelMismatch,    // no chapter model fits: not written (never guess a chapter)
  BehindGuard,      // written percent would move the phone backward
  SerializeEmpty,   // no stamp to preserve
  PutFailed,        // PUT / read-back / cross-check failed (see status)
};

// --- exact whole-book position scan ------------------------------------------
// One pass over the local TXT source counting characters under every
// Moon+ counting convention (exact_write::Counter), with snapshots at
// the current spine's source-range start/end and at the reader's
// visible offset inside it. Only the classification of a codepoint
// matters (ASCII control/space vs other, leading BOM), so decoding
// is lead-byte arithmetic per encoding, not full transcoding:
//  - UTF-8: sequence length from the lead byte; EF BB BF is the BOM.
//  - GBK/Big5: bytes >= 0x80 pair up; trail bytes are >= 0x40, so
//    \r, \n and space can never hide inside a pair.
//  - GB18030: 0x81-0xFE followed by 0x30-0x39 is a 4-byte sequence,
//    otherwise a 2-byte pair.
//  - UTF-16: 2-byte units, surrogate pairs count once, FEFF is BOM.
// Invalid bytes count as one replacement character each, matching
// txt_encoding::decodeOne's resync closely enough for counting; a
// book whose scan totals match no convention against the healthy
// .po falls back to the percent-scaled write (chooseExactWrite).
// Returns false (caller falls back) when the chapter index -- the
// authoritative encoding record -- is absent or stale: sync must
// not build indexes, only read them.

bool decodeNextForCount(const txt_encoding::Encoding encoding, const uint8_t* data, const size_t length,
                        const bool eof, uint32_t& codepoint, size_t& consumed) {
  codepoint = 0x100;  // non-ASCII marker; exact value never matters here
  consumed = 1;
  if (length == 0) return false;
  const uint8_t first = data[0];
  switch (encoding) {
    case txt_encoding::Encoding::Utf16Le:
    case txt_encoding::Encoding::Utf16Be: {
      if (length < 2) return eof;  // truncated unit: count once at EOF
      const uint16_t unit = encoding == txt_encoding::Encoding::Utf16Le
                                ? static_cast<uint16_t>(first | (data[1] << 8))
                                : static_cast<uint16_t>((first << 8) | data[1]);
      consumed = 2;
      if (unit == 0xFEFF) {
        codepoint = 0xFEFF;
      } else if (unit < 0x80) {
        codepoint = unit;
      } else if (unit >= 0xD800 && unit <= 0xDBFF) {
        if (length < 4 && !eof) return false;  // wait for the low surrogate
        if (length >= 4) {
          const uint16_t low = encoding == txt_encoding::Encoding::Utf16Le
                                   ? static_cast<uint16_t>(data[2] | (data[3] << 8))
                                   : static_cast<uint16_t>((data[2] << 8) | data[3]);
          if (low >= 0xDC00 && low <= 0xDFFF) consumed = 4;
        }
      }
      return true;
    }
    case txt_encoding::Encoding::Gbk:
    case txt_encoding::Encoding::Big5: {
      if (first < 0x80) {
        codepoint = first;
        return true;
      }
      if (length < 2 && !eof) return false;
      consumed = length >= 2 ? 2 : 1;
      return true;
    }
    case txt_encoding::Encoding::Gb18030: {
      if (first < 0x80) {
        codepoint = first;
        return true;
      }
      if (length < 2 && !eof) return false;
      if (length >= 2 && data[1] >= 0x30 && data[1] <= 0x39) {
        if (length < 4 && !eof) return false;
        consumed = length >= 4 ? 4 : length;
      } else {
        consumed = length >= 2 ? 2 : 1;
      }
      return true;
    }
    default: {  // Utf8 / Unknown: lead-byte sequence lengths
      if (first < 0x80) {
        codepoint = first;
        return true;
      }
      const size_t want = first >= 0xF0 ? 4 : first >= 0xE0 ? 3 : first >= 0xC2 ? 2 : 1;
      if (want == 1) {
        codepoint = 0xFFFD;
        return true;
      }
      if (length < want && !eof) return false;
      consumed = length >= want ? want : length;
      if (want == 3 && length >= 3 && first == 0xEF && data[1] == 0xBB && data[2] == 0xBF) {
        codepoint = 0xFEFF;
      }
      return true;
    }
  }
}

bool scanTxtExactCounts(const Entry& local, Epub& epub, exact_write::Counter& counter, uint32_t& fileSizeOut) {
  Txt txt(local.localPath, "/.crosspoint");
  if (!txt.load() || txt.getFileSize() == 0 || txt.getFileSize() >= UINT32_MAX) return false;
  const uint32_t fileSize = static_cast<uint32_t>(txt.getFileSize());
  HalFile chapters;
  txt_encoding::Encoding encoding = txt_encoding::Encoding::Unknown;
  uint32_t chapterCount = 0;
  if (!txt.openChapterIndex(chapters, encoding, chapterCount)) {
    LOG_DBG("SYNC", "Moon+ exact scan skipped %s: no valid chapter index (encoding unknown)", local.file.c_str());
    return false;
  }
  // Current spine's source range: chapter-spine hrefs encode it
  // exactly ("txt/<start>-<end>.html", Txt::parseSpineRange); the
  // single-spine layout's range is the whole file and its visible
  // offset is already whole-book.
  uint32_t spineStart = 0;
  uint32_t spineEnd = fileSize;
  if (epub.getSpineItemsCount() > 1) {
    if (local.spine < 0 || local.spine >= epub.getSpineItemsCount() ||
        !Txt::parseSpineRange(epub.getSpineItem(local.spine).href, spineStart, spineEnd) || spineEnd > fileSize) {
      LOG_DBG("SYNC", "Moon+ exact scan skipped %s: spine %d has no source range", local.file.c_str(), local.spine);
      return false;
    }
  }
  // Visible characters consumed in the spine at the reader's place:
  // the spine's first character is visible offset 1 (generated body
  // newline), so target = visibleOffset-1. Without a visible offset
  // the caller interpolates by page fraction between the spine
  // start/end snapshots instead.
  const uint32_t targetVisible =
      local.hasVisibleOffset ? (local.visibleOffset > 0 ? local.visibleOffset - 1 : 0) : UINT32_MAX;

  HalFile source;
  if (!Storage.openFileForRead("SYNC", local.localPath, source)) return false;
  // One 8 KiB read chunk on the heap: task stacks cannot hold it,
  // and smaller reads multiply SD transactions over a multi-MB book.
  auto buffer = makeUniqueNoThrow<uint8_t[]>(8192);
  if (!buffer) {
    LOG_ERR("SYNC", "Moon+ exact scan skipped %s: OOM for read buffer", local.file.c_str());
    return false;
  }
  uint32_t pos = 0;         // source byte offset of buffer[0]
  size_t buffered = 0;      // valid bytes in buffer (carry + fresh)
  bool spineStarted = false;
  bool spineEnded = false;
  while (true) {
    const int got = source.read(buffer.get() + buffered, 8192 - buffered);
    if (got < 0) return false;
    const bool eof = got == 0;
    buffered += static_cast<size_t>(got);
    size_t offset = 0;
    while (offset < buffered) {
      const uint32_t charPos = pos + static_cast<uint32_t>(offset);
      if (!spineStarted && charPos >= spineStart) {
        counter.markSpineStart(targetVisible);
        spineStarted = true;
      }
      if (spineStarted && !spineEnded && charPos >= spineEnd) {
        counter.markSpineEnd();
        spineEnded = true;
      }
      uint32_t codepoint = 0;
      size_t consumed = 0;
      if (!decodeNextForCount(encoding, buffer.get() + offset, buffered - offset, eof, codepoint, consumed)) {
        break;  // incomplete sequence: carry the tail into the next read
      }
      counter.feed(codepoint);
      offset += consumed;
    }
    pos += static_cast<uint32_t>(offset);
    buffered -= offset;
    if (buffered > 0) std::memmove(buffer.get(), buffer.get() + offset, buffered);
    if (eof) break;
    if (pos >= fileSize && buffered == 0) break;
  }
  if (!spineStarted) return false;
  if (!spineEnded) counter.markSpineEnd();
  if (pos != fileSize) {
    LOG_ERR("SYNC", "Moon+ exact scan %s read %u of %u bytes; falling back", local.file.c_str(),
            static_cast<unsigned>(pos), static_cast<unsigned>(fileSize));
    return false;
  }
  fileSizeOut = fileSize;
  const exact_write::Counts& total = counter.totalCounts();
  LOG_DBG("SYNC",
          "Moon+ exact scan %s encoding=%d fileBytes=%u spineRange=%u-%u targetVisible=%u totals raw=%llu "
          "normalized=%llu visible=%llu noNewline=%llu",
          local.file.c_str(), static_cast<int>(encoding), static_cast<unsigned>(fileSize),
          static_cast<unsigned>(spineStart), static_cast<unsigned>(spineEnd),
          static_cast<unsigned>(targetVisible), static_cast<unsigned long long>(total.v[exact_write::Raw]),
          static_cast<unsigned long long>(total.v[exact_write::NormalizedNewline]),
          static_cast<unsigned long long>(total.v[exact_write::Visible]),
          static_cast<unsigned long long>(total.v[exact_write::NoNewline]));
  return true;
}

// Write SamOS's furthest position back into an existing Moon+ .po.
// Rules, each learned from a real-device failure or the MoonSync
// reverse-engineering notes:
//  - Preserve Moon+'s stamp (install id) and sub verbatim; inventing a
//    stamp makes Moon+ discard the position (book start).
//  - Chapter numbering is Moon+'s own. Validate the model (spine index,
//    TOC index, TXT chapters-only index) against the existing .po
//    position's percent; when no model fits, write NOTHING. The
//    v3.14/v3.15 fallback wrote the unvalidated local chapter anyway
//    and the phone discarded it (chapter 1492 / offset 698 / 49.99%
//    into a whole-book TXT .po, phone reopened at chapter 1): a
//    skipped write leaves the phone where it was, a wrong chapter
//    destroys its position. The write shape follows the .po
//    filename / book type (moon_po::isWholeBookTxtShape), never the
//    existing content -- v3.16 keyed on chapter 0 in the file, so
//    the .txt.po v3.15 had poisoned with chapter 1492 was misread
//    as chapter-model and v3.16 wrote chapter 1519. A local EPUB
//    copy of a phone TXT book still writes chapter 0 + whole-book
//    offset, and a poisoned offset never sets the written scale.
//  - Offset and percent must agree: with a visible offset, write it as
//    the in-chapter character offset with the local percent; without
//    one, write chapter start (#0) with the chapter-start percent.
// On success `written` holds the position as written. `httpStatus`
// carries the PUT/read-back status when the transport failed (0 when
// a guard/model check skipped the write on purpose), and `outcome`
// names the result either way, so the caller can show the concrete
// reason instead of reporting silent success.
bool writeMoonPosition(const MoonFile& file, const Entry& local, const moon_po::Calibration& calibration,
                       moon_po::Position& written, int& httpStatus, MoonWriteOutcome& outcome) {
  httpStatus = 0;
  outcome = MoonWriteOutcome::ModelMismatch;
  if (!file.entry.moonPos.compact) {
    LOG_DBG("SYNC", "Moon+ write skipped %s: not a compact .po", file.name.c_str());
    outcome = MoonWriteOutcome::NotCompact;
    return false;
  }
  auto epub = makeUniqueNoThrow<Epub>(local.localPath, "/.crosspoint");
  if (!epub || !epub->load(false, true)) {
    LOG_DBG("SYNC", "Moon+ write skipped %s: book load failed", file.name.c_str());
    outcome = MoonWriteOutcome::BookLoadFailed;
    return false;
  }
  const bool isTxt = Txt::isTxtOrMd(local.localPath);
  const int moonChapter = file.entry.moonChapter;
  const int moonPercent = file.entry.percentX100;

  if (moon_po::isWholeBookTxtShape(file.name, isTxt, file.entry.moonPos)) {
    // Real TXT .po sample: chapter 0, offset = whole-book character
    // count, percent two decimals. Write the same shape: total chars
    // from Moon+'s own offset/percent, local offset scaled by percent
    // so offset and percent stay mutually consistent.
    // Total chars from the file's own offset/percent only when that
    // pair is plausible against the local book size; a poisoned .po
    // (chapter 1492 / offset 698 / 49.99% written by v3.15) implies a
    // 1,396-char book and must not set the written offset's scale.
    const uint32_t bookBytes = static_cast<uint32_t>(epub->getBookSize());
    uint64_t estimatedTotal = 0;
    int spineStartX100 = 0, spineEndX100 = 0;
    if (local.hasVisibleOffset && spinePercentRange(*epub, local.spine, spineStartX100, spineEndX100)) {
      const uint32_t spineStartBytes =
          local.spine == 0 ? 0 : static_cast<uint32_t>(epub->getCumulativeSpineItemSize(local.spine - 1));
      const uint32_t spineBytes =
          static_cast<uint32_t>(epub->getCumulativeSpineItemSize(local.spine)) - spineStartBytes;
      estimatedTotal = moon_po::estimateTotalCharsFromSpine(bookBytes, spineBytes, spineStartX100, spineEndX100,
                                                            local.percentX100, local.visibleOffset);
    }
    const uint64_t totalChars = moon_po::wholeBookTotalChars(file.entry.moonPos, bookBytes, estimatedTotal);
    moon_po::Position pos = file.entry.moonPos;  // stamp/sub/decimals/ending preserved
    pos.chapter = 0;
    // Fallback write (poisoned .po, MD, scan failure): percent in
    // Moon+'s scale (local estimate + learned drift), offset scaled
    // from that percent through the total above. This is the v3.17
    // arithmetic whose percent bias (byte ratio + page fraction +
    // drift + 0.01% quantization) put the phone 1-2 chapters past
    // the reader; it remains only where exact counting cannot
    // calibrate (see exact_write in SamProgressSync.h).
    pos.percentX100 = moon_po::writtenPercentFor(local.percentX100, calibration);
    pos.offset = moon_po::wholeBookWrittenOffset(totalChars, pos.percentX100);
    // Exact write when the existing pair is healthy calibration
    // evidence: scan the TXT source, let the pair's implied total
    // identify Moon+'s counting convention, and write the exact
    // character count to the reader's place (spine source range +
    // visible offset), percent derived from offset/total. A
    // poisoned pair never reaches the scan, so the bad-.po recovery
    // above is unchanged.
    uint64_t impliedTotal = 0;
    const bool moonPairHealthy =
        exact_write::healthyImpliedTotal(file.entry.moonPos.offset, moonPercent, bookBytes, impliedTotal);
    bool exactUsed = false;
    if (moonPairHealthy && isTxt && !FsHelpers::hasMarkdownExtension(local.localPath)) {
      exact_write::Counter counter;
      uint32_t scannedFileSize = 0;
      if (scanTxtExactCounts(local, *epub, counter, scannedFileSize)) {
        const exact_write::Counts positionCounts =
            local.hasVisibleOffset
                ? counter.positionCounts()
                : exact_write::interpolateCounts(counter.spineStartCounts(), counter.spineEndCounts(),
                                                 local.page, local.totalPages);
        const exact_write::ExactWrite exact = exact_write::chooseExactWrite(
            positionCounts, counter.totalCounts(), file.entry.moonPos.offset, moonPercent, scannedFileSize);
        if (exact.useExact) {
          LOG_DBG("SYNC",
                  "Moon+ exact write %s convention=%d total=%llu implied=%llu offset %u->%u percent %d->%d "
                  "(local percent=%d drift=%d)",
                  file.name.c_str(), exact.convention, static_cast<unsigned long long>(exact.totalChars),
                  static_cast<unsigned long long>(impliedTotal), static_cast<unsigned>(pos.offset),
                  static_cast<unsigned>(exact.offset), pos.percentX100, exact.percentX100, local.percentX100,
                  calibration.driftX100());
          pos.offset = exact.offset;
          pos.percentX100 = exact.percentX100;
          exactUsed = true;
        } else {
          LOG_DBG("SYNC",
                  "Moon+ exact write %s: no convention matches implied total=%llu; percent-scaled fallback",
                  file.name.c_str(), static_cast<unsigned long long>(impliedTotal));
        }
      }
    }
    if (!exactUsed && moonPairHealthy && local.hasVisibleOffset && epub->getSpineItemsCount() > 1 &&
        local.spine >= 0 && local.spine < epub->getSpineItemsCount()) {
      // No scan (EPUB local copy / MD / scan failure): anchor at the
      // spine's exact byte boundary + in-spine visible offset
      // through the healthy total, instead of the page-fraction
      // percent. Density error at the boundary remains; drift and
      // percent quantization no longer enter the offset.
      const uint32_t spineStartBytes =
          local.spine == 0 ? 0 : static_cast<uint32_t>(epub->getCumulativeSpineItemSize(local.spine - 1));
      const exact_write::ExactWrite boundary =
          exact_write::boundaryWrite(impliedTotal, spineStartBytes, bookBytes, local.visibleOffset);
      if (boundary.useExact) {
        LOG_DBG("SYNC", "Moon+ boundary write %s spineStartBytes=%u visibleOffset=%u offset %u->%u percent %d->%d",
                file.name.c_str(), static_cast<unsigned>(spineStartBytes),
                static_cast<unsigned>(local.visibleOffset), static_cast<unsigned>(pos.offset),
                static_cast<unsigned>(boundary.offset), pos.percentX100, boundary.percentX100);
        pos.offset = boundary.offset;
        pos.percentX100 = boundary.percentX100;
        exactUsed = true;
      }
    }
    if (!exact_write::writtenAcceptable(pos.percentX100, moonPercent, pos.offset, file.entry.moonPos.offset,
                                        moonPairHealthy)) {
      LOG_DBG("SYNC", "Moon+ write skipped %s: written percent=%d behind moon percent=%d (whole-book TXT)",
              file.name.c_str(), pos.percentX100, moonPercent);
      outcome = MoonWriteOutcome::BehindGuard;
      return false;
    }
    const std::string body = moon_po::serialize(pos);
    if (body.empty()) {
      LOG_DBG("SYNC", "Moon+ write skipped %s: serialize empty (whole-book TXT)", file.name.c_str());
      outcome = MoonWriteOutcome::SerializeEmpty;
      return false;
    }
    bool verified = false;
    httpStatus = putMoonBody(file, body, pos, verified);
    if (!verified) {
      LOG_ERR("SYNC", "Moon+ write %s not verified (status=%d) body=%s", file.name.c_str(), httpStatus,
              body.c_str());
      outcome = MoonWriteOutcome::PutFailed;
      return false;
    }
    written = pos;
    outcome = MoonWriteOutcome::Written;
    LOG_DBG("SYNC", "Moon+ wrote %s exact=%d body=%s", file.name.c_str(), exactUsed ? 1 : 0, body.c_str());
    return true;
  }

  struct Model {
    int writeChapter;      // chapter number for the local position
    int validateSpine;     // spine whose percent range the existing .po must fit
    int chapterStartX100;  // percent at the local chapter's start
    int chapterEndX100 = 10000;  // percent at the local chapter's end
    bool offsetFromSpine;  // local visibleOffset is chapter-relative
  };
  std::vector<Model> models;
  const auto addModel = [&](const int writeChapter, const int validateSpine, const int localChapterSpine,
                            const bool offsetFromSpine) {
    int start = 0, end = 0, localStart = 0, localEnd = 0;
    if (writeChapter < 0 || !spinePercentRange(*epub, validateSpine, start, end) ||
        !spinePercentRange(*epub, localChapterSpine, localStart, localEnd)) {
      return;
    }
    (void)end;
    models.push_back(Model{writeChapter, validateSpine, localStart, localEnd, offsetFromSpine});
  };
  if (isTxt) {
    // SamOS TXT TOC: synthetic title entry, then detected chapters.
    // Moon+ chapters are the detected chapters, so tocIndex-1 is the
    // principled model; tocIndex is the fallback if Moon+ counted a
    // preface/title chapter too. Validation spine: the TOC entry the
    // existing Moon+ chapter would map to under each model.
    const auto tocSpine = [&](const int tocIndex) {
      return tocIndex >= 0 && tocIndex < epub->getTocItemsCount() ? epub->getTocItem(tocIndex).spineIndex : -1;
    };
    // Single-spine TXT: every TOC entry shares spine 0, so validate by
    // the TOC entry's source-offset ratio range instead (handled below
    // through validateSpine == -2 marker).
    if (epub->getSpineItemsCount() == 1) {
      models.push_back(Model{local.tocIndex - 1, -2, 0, 10000, false});
      models.push_back(Model{local.tocIndex, -3, 0, 10000, false});
    } else {
      // Chapter-spine TXT: visibleOffset is spine-relative, which is
      // chapter-relative only on the chapter's first spine (a huge
      // chapter's chunk continuations inherit the TOC index).
      const bool offsetIsChapterRelative = local.spine == tocSpine(local.tocIndex);
      addModel(local.tocIndex - 1, tocSpine(moonChapter + 1), tocSpine(local.tocIndex), offsetIsChapterRelative);
      addModel(local.tocIndex, tocSpine(moonChapter), tocSpine(local.tocIndex), offsetIsChapterRelative);
    }
  } else {
    addModel(local.spine, moonChapter, local.spine, true);
    const int tocSpineOfMoon = moonChapter >= 0 && moonChapter < epub->getTocItemsCount()
                                   ? epub->getTocItem(moonChapter).spineIndex
                                   : -1;
    const int tocSpineOfLocal = local.tocIndex >= 0 && local.tocIndex < epub->getTocItemsCount()
                                    ? epub->getTocItem(local.tocIndex).spineIndex
                                    : -1;
    // TOC-anchor model: offset base inside the spine is unknown, so this
    // model writes chapter start only.
    addModel(local.tocIndex, tocSpineOfMoon, tocSpineOfLocal, false);
  }

  const auto tocRatioRange = [&](const int tocIndex, int& startX100, int& endX100) {
    const size_t bookSize = epub->getBookSize();
    if (bookSize == 0 || tocIndex < 0 || tocIndex >= epub->getTocItemsCount()) return false;
    const auto anchorRatio = [&](const int i, int& ratioX100) {
      const auto toc = epub->getTocItem(i);
      if (toc.anchor.rfind("txt-", 0) != 0) return false;
      ratioX100 = static_cast<int>(std::atof(toc.anchor.c_str() + 4) * 10000.0 / bookSize);
      return true;
    };
    if (!anchorRatio(tocIndex, startX100)) return false;
    endX100 = 10000;
    for (int i = tocIndex + 1; i < epub->getTocItemsCount(); ++i) {
      int ratio = 0;
      if (anchorRatio(i, ratio) && ratio > startX100) {
        endX100 = ratio;
        break;
      }
    }
    return true;
  };

  const Model* best = nullptr;
  int bestDistance = 301;
  int bestChapterStart = 0;
  int bestChapterEnd = 10000;
  for (const Model& model : models) {
    int start = 0, end = 0, localStart = 0, localEnd = 0;
    bool ok = false;
    if (model.validateSpine == -2 || model.validateSpine == -3) {
      // Single-spine TXT ratio validation; -2 = chapters-only model
      // (Moon+ chapter c is TOC entry c+1), -3 = TOC-index model.
      const int validateToc = model.validateSpine == -2 ? moonChapter + 1 : moonChapter;
      ok = tocRatioRange(validateToc, start, end) && tocRatioRange(local.tocIndex, localStart, localEnd);
    } else {
      ok = spinePercentRange(*epub, model.validateSpine, start, end);
      localStart = model.chapterStartX100;
      localEnd = model.chapterEndX100;
    }
    if (!ok || model.writeChapter < 0) continue;
    const int distance = moon_po::percentRangeDistance(moonPercent, start, end);
    if (distance < bestDistance) {
      bestDistance = distance;
      best = &model;
      bestChapterStart = localStart;
      bestChapterEnd = localEnd;
    }
  }
  moon_po::Position pos = file.entry.moonPos;  // stamp + sub preserved
  if (!best) {
    // No chapter model validates against Moon+'s own percent: do not
    // write. Writing the local chapter number anyway is what put
    // chapter 1492 / offset 698 / 49.99% into a whole-book TXT .po
    // on device and sent the phone back to chapter 1. The result
    // screen names this reason; the phone keeps its position.
    LOG_DBG("SYNC",
            "Moon+ chapter model mismatch %s: not written (moonPercent=%d moonChapter=%d bestDistance=%d "
            "localPercent=%d localSpine=%d localToc=%d spineCount=%d models=%u isTxt=%d)",
            file.name.c_str(), moonPercent, moonChapter, bestDistance, local.percentX100, local.spine,
            local.tocIndex, epub->getSpineItemsCount(), static_cast<unsigned>(models.size()), isTxt ? 1 : 0);
    outcome = MoonWriteOutcome::ModelMismatch;
    return false;
  }

  pos.chapter = best->writeChapter;
  if (best->offsetFromSpine && local.hasVisibleOffset) {
    pos.offset = local.visibleOffset;
    pos.percentX100 = local.percentX100;
  } else if (!isTxt || epub->getSpineItemsCount() > 1) {
    pos.offset = 0;
    pos.percentX100 = bestChapterStart;
  } else {
    // Single-spine TXT: visibleOffset is whole-book; the in-chapter
    // offset is what remains after the chapter's visible start.
    uint32_t chapterVisible = 0;
    const auto toc = local.tocIndex >= 0 && local.tocIndex < epub->getTocItemsCount()
                         ? epub->getTocItem(local.tocIndex)
                         : BookMetadataCache::TocEntry{};
    if (local.hasVisibleOffset && !toc.anchor.empty() &&
        Txt::resolveChapterPosition(local.localPath, epub->getCachePath(), toc.anchor, chapterVisible) &&
        local.visibleOffset >= chapterVisible) {
      pos.offset = local.visibleOffset - chapterVisible;
      pos.percentX100 = local.percentX100;
    } else {
      pos.offset = 0;
      pos.percentX100 = bestChapterStart;
    }
  }
  // Chapter/offset/percent must agree in the local scale; a degraded
  // local percent outside its chapter's range degrades to a
  // chapter-start write instead of an inconsistent trio.
  if (!moon_po::writtenTrioConsistent(bestChapterStart, bestChapterEnd, pos.percentX100, pos.offset)) {
    LOG_DBG("SYNC", "Moon+ trio inconsistent %s: chapter=%d offset=%u percent=%d range=%d-%d, chapter start",
            file.name.c_str(), pos.chapter, static_cast<unsigned>(pos.offset), pos.percentX100,
            bestChapterStart, bestChapterEnd);
    pos.offset = 0;
    pos.percentX100 = bestChapterStart;
  }
  // Express the written percent in Moon+'s scale (see whole-book
  // branch): chapter-start and local percents above are local
  // byte-ratio estimates.
  pos.percentX100 = moon_po::writtenPercentFor(pos.percentX100, calibration);
  // Never move the phone backward: a chapter-start percent behind the
  // phone's current percent (wrong numbering model, offset unknown)
  // would pull it back, in the worst case to the book start.
  if (!moon_po::writtenPercentAcceptable(pos.percentX100, moonPercent)) {
    LOG_DBG("SYNC", "Moon+ write skipped %s: written percent=%d chapter=%d behind moon percent=%d",
            file.name.c_str(), pos.percentX100, pos.chapter, moonPercent);
    outcome = MoonWriteOutcome::BehindGuard;
    return false;
  }
  const std::string body = moon_po::serialize(pos);
  if (body.empty()) {
    LOG_DBG("SYNC", "Moon+ write skipped %s: serialize empty chapter=%d", file.name.c_str(), pos.chapter);
    outcome = MoonWriteOutcome::SerializeEmpty;
    return false;
  }
  bool verified = false;
  httpStatus = putMoonBody(file, body, pos, verified);
  LOG_DBG("SYNC", "Moon+ write %s %s -> %d verified=%d", file.name.c_str(), body.c_str(), httpStatus,
          verified ? 1 : 0);
  if (!verified) {
    outcome = MoonWriteOutcome::PutFailed;
    return false;
  }
  written = pos;
  outcome = MoonWriteOutcome::Written;
  return true;
}

std::string serializeMerged(const std::vector<Entry>& entries) {
  JsonDocument doc;
  doc["app"] = "SamOS";
  doc["version"] = 1;
  doc["updatedAt"] = nowUnix();
  JsonArray books = doc["books"].to<JsonArray>();
  for (const Entry& entry : entries) {
    JsonObject book = books.add<JsonObject>();
    book["title"] = entry.title;
    book["file"] = entry.file;
    book["chapter"] = entry.chapter;
    book["percent"] = entry.percentX100 / 100.0f;
    book["spine"] = entry.spine;
    book["spineCount"] = entry.spineCount;
    book["page"] = entry.page;
    book["totalPages"] = entry.totalPages;
    book["updatedAt"] = entry.updatedAt;
  }
  std::string body;
  serializeJson(doc, body);
  return body;
}

uint32_t cachedLastSyncAt = 0;
bool lastSyncLoaded = false;

}  // namespace

uint32_t lastSyncAt() {
  if (!lastSyncLoaded) {
    cachedLastSyncAt = loadState().lastSyncAt;
    lastSyncLoaded = true;
  }
  return cachedLastSyncAt;
}

Result syncNow() {
  Result result;
  SAM_WEBDAV_STORE.ensureLoaded();
  if (!SAM_WEBDAV_STORE.isConfigured()) {
    result.error = Error::NotConfigured;
    return result;
  }
  const std::string fileUrl = SAM_WEBDAV_STORE.progressFileUrl();
  if (heapTooLowForTls(fileUrl)) {
    result.error = Error::LowMemory;
    return result;
  }
  WifiPowerSaveGuard psGuard;

  // 1. Fetch the remote file. 404 is the first sync, not an error.
  std::vector<Entry> remote;
  const HttpResult get = request("GET", fileUrl);
  result.httpCode = get.status;
  if (get.status == 401 || get.status == 403) {
    result.error = Error::Auth;
    return result;
  }
  if (get.status == -2) {
    result.error = Error::BadData;
    return result;
  }
  if (get.status < 0) {
    result.error = Error::Network;
    return result;
  }
  if (get.status == 200) {
    if (!parseRemote(get.body, remote)) {
      result.error = Error::BadData;
      return result;
    }
  } else if (get.status != 404) {
    result.error = Error::Http;
    return result;
  }

  // 2. Merge. Two channels, decided independently per book:
  //  - Moon+ (.po): position comparison, furthest wins -- the
  //    CrossPoint/RickyOS KOReader smart-sync rule (see
  //    moon_po::decideSync). No snapshot, movement, echo, or timestamp
  //    gate: v3.5-v3.10 layered those and both directions stopped
  //    updating on the real device.
  //  - SamOS progress.json: newer updatedAt wins, as before -- but
  //    never for a book with a matched .po. A stale json entry (our own
  //    previous upload) outranking a chosen Moon+ import by timestamp
  //    was one of the both-directions-blocked paths; for those books
  //    the .po is the cross-device channel and the json entry is just
  //    carried along in the upload.
  const State state = loadState();
  std::vector<Entry> local = collectLocal(state);
  // Attach each book's calibration pair from the state snapshot.
  for (Entry& entry : local) {
    if (const Entry* known = findSnapshot(state.books, entry)) {
      entry.moonCalibration = known->moonCalibration;
    }
    LOG_DBG("SYNC", "Local %s percent=%d spine=%d/%d page=%d/%d offset=%u(%d) calib=%d baseLocal=%d baseMoon=%d "
                    "drift=%d",
            entry.file.c_str(), entry.percentX100, entry.spine, entry.spineCount, entry.page, entry.totalPages,
            static_cast<unsigned>(entry.visibleOffset), entry.hasVisibleOffset ? 1 : 0,
            entry.moonCalibration.valid() ? 1 : 0, entry.moonCalibration.baseLocalPercentX100,
            entry.moonCalibration.baseMoonPercentX100, entry.moonCalibration.driftX100());
  }
  // Moon+ Reader positions from the same account (non-fatal when absent).
  const std::vector<MoonFile> moonFiles = fetchMoonPositions(local);
  std::vector<Entry> merged = local;

  // Per-book Moon+ plan, executed in steps 3 (import) and 3b (write).
  // A book can match several .po files (same title in two formats, or
  // "Title - Author" beside "<book file>"); only one is the file the
  // phone reads. v3.11 keyed decisions by book and read back the
  // first file's decision for every file, so a duplicate within
  // epsilon of the local percent shadowed the phone's file and the
  // write loop skipped both (phone stayed at its last upload) while
  // import, decided per file, still worked. planSync decides per
  // file against the unmutated local percent: import the furthest
  // phone file once, write every file the reader is ahead of.
  std::vector<char> moonWrite(moonFiles.size(), 0);
  // Per-file decision for the result screen (-1 = never decided,
  // e.g. past the plan cap): the user must see WHY nothing was
  // written, not just that the upload succeeded.
  std::vector<int> moonDecision(moonFiles.size(), -1);
  std::vector<char> moonAssigned(moonFiles.size(), 0);
  std::vector<std::string> moonKeys;
  const auto hasMoonDecision = [&moonKeys](const std::string& key) {
    for (const std::string& known : moonKeys) {
      if (known == key) return true;
    }
    return false;
  };

  for (size_t candidateIndex = 0; candidateIndex < merged.size(); ++candidateIndex) {
    std::vector<size_t> fileIndices;
    for (size_t i = 0; i < moonFiles.size(); ++i) {
      if (!moonFiles[i].fetched || moonAssigned[i]) continue;
      if (!moonFileMatches(moonFiles[i].name, merged[candidateIndex])) continue;
      // A .po matched by several local copies belongs to the furthest
      // copy (moon_po::furthestCandidateIndex): the first match may be
      // a stale duplicate sitting just ahead of the phone, which
      // claimed the file, decided WriteLocal on its own percent, and
      // left the copy actually being read (chapter 2319 vs phone
      // 1470) unconsulted. The write loop below picks the same
      // furthest copy, so plan and write always agree on the entry
      // (percent, TOC index, calibration).
      std::vector<int> percents;
      std::vector<char> matches;
      percents.reserve(merged.size());
      matches.reserve(merged.size());
      for (const Entry& candidate : merged) {
        percents.push_back(candidate.percentX100);
        matches.push_back(!candidate.localPath.empty() && moonFileMatches(moonFiles[i].name, candidate) ? 1 : 0);
      }
      if (moon_po::furthestCandidateIndex(percents.data(), matches.data(),
                                          static_cast<int>(merged.size())) != static_cast<int>(candidateIndex)) {
        continue;
      }
      fileIndices.push_back(i);
    }
    if (fileIndices.empty()) continue;
    for (const size_t i : fileIndices) moonAssigned[i] = 1;
    moonKeys.push_back(keyOf(merged[candidateIndex]));
    std::vector<int> moonPercents;
    moonPercents.reserve(fileIndices.size());
    for (const size_t i : fileIndices) moonPercents.push_back(moonFiles[i].entry.percentX100);
    const moon_po::Calibration calibration = merged[candidateIndex].moonCalibration;
    const moon_po::SyncPlan plan = moon_po::planSyncCalibrated(
        merged[candidateIndex].percentX100, moonPercents.data(), static_cast<int>(moonPercents.size()), calibration);
    if (static_cast<int>(fileIndices.size()) > plan.fileCount) {
      LOG_ERR("SYNC", "Moon+ %s matches %u .po files, planning only first %d", merged[candidateIndex].file.c_str(),
              static_cast<unsigned>(fileIndices.size()), plan.fileCount);
    }
    for (int i = 0; i < plan.fileCount; ++i) {
      const MoonFile& moon = moonFiles[fileIndices[i]];
      const moon_po::SyncDecision decision = plan.perFile[i];
      moonWrite[fileIndices[i]] = decision == moon_po::SyncDecision::WriteLocal ? 1 : 0;
      moonDecision[fileIndices[i]] = static_cast<int>(decision);
      LOG_DBG("SYNC",
              "Moon+ %s decision=%s localFile=%s local percent=%d spine=%d/%d page=%d offset=%u(%d) updatedAt=%u "
              "moon percent=%d chapter=%d offset=%u mtime=%u calib=%d drift=%d moonInLocalScale=%d "
              "baseLocal=%d baseMoon=%d",
              moon.name.c_str(), moon_po::syncDecisionName(decision), merged[candidateIndex].file.c_str(),
              merged[candidateIndex].percentX100, merged[candidateIndex].spine,
              merged[candidateIndex].spineCount, merged[candidateIndex].page,
              static_cast<unsigned>(merged[candidateIndex].visibleOffset),
              merged[candidateIndex].hasVisibleOffset ? 1 : 0,
              static_cast<unsigned>(merged[candidateIndex].updatedAt), moon.entry.percentX100,
              moon.entry.moonChapter, static_cast<unsigned>(moon.entry.moonPos.offset),
              static_cast<unsigned>(moon.entry.updatedAt), calibration.valid() ? 1 : 0, calibration.driftX100(),
              moon.entry.percentX100 - calibration.driftX100(), calibration.baseLocalPercentX100,
              calibration.baseMoonPercentX100);
    }
    if (!calibration.valid() && plan.importIndex < 0 && fileIndices.size() == 1 &&
        plan.perFile[0] == moon_po::SyncDecision::SamePlace) {
      // First calibration for this book: raw percents already agree,
      // so this place is a known same place in both scales. Capture
      // once; later same-place syncs must NOT refresh the pair (that
      // would absorb sub-epsilon segments into the drift).
      merged[candidateIndex].moonCalibration =
          moon_po::Calibration{merged[candidateIndex].percentX100, moonPercents[0]};
      LOG_DBG("SYNC", "Moon+ calibration captured (same-place) %s baseLocal=%d baseMoon=%d drift=%d",
              merged[candidateIndex].file.c_str(), merged[candidateIndex].percentX100, moonPercents[0],
              merged[candidateIndex].moonCalibration.driftX100());
    }
    if (plan.importIndex >= 0) {
      Entry& candidate = merged[candidateIndex];
      const std::string localPath = candidate.localPath;
      const std::string title = candidate.title;
      const std::string file = candidate.file;
      const int tocIndex = candidate.tocIndex;
      const moon_po::Calibration priorCalibration = candidate.moonCalibration;
      candidate = moonFiles[fileIndices[plan.importIndex]].entry;
      candidate.localPath = localPath;
      candidate.title = title;
      candidate.file = file;
      candidate.tocIndex = tocIndex;
      // Keep the old pair until the import apply verifies a new one;
      // a failed apply must retry from the same evidence.
      candidate.moonCalibration = priorCalibration;
    }
  }
  for (const Entry& remoteEntry : remote) {
    const std::string key = keyOf(remoteEntry);
    Entry* match = nullptr;
    for (Entry& candidate : merged) {
      if (keyOf(candidate) == key) {
        match = &candidate;
        break;
      }
    }
    if (!match) {
      if (merged.size() < kMaxBooks) merged.push_back(remoteEntry);
    } else if (hasMoonDecision(keyOf(*match))) {
      LOG_DBG("SYNC", "SamOS json entry for %s ignored: Moon+ .po decides this book (json percent=%d updatedAt=%u)",
              match->file.c_str(), remoteEntry.percentX100, static_cast<unsigned>(remoteEntry.updatedAt));
    } else if (remoteEntry.updatedAt > match->updatedAt) {
      const std::string localPath = match->localPath;
      const int tocIndex = match->tocIndex;
      const moon_po::Calibration priorCalibration = match->moonCalibration;
      *match = remoteEntry;
      match->localPath = localPath;  // keep where this device holds the book
      match->tocIndex = tocIndex;
      match->moonCalibration = priorCalibration;
    }
  }

  // 3. Apply remote winners to the local books.
  int moonImportsApplied = 0;
  int moonWritesVerified = 0;
  int moonWrittenChapter = -1;   // first verified write, for the result screen
  int moonWrittenPercentX100 = 0;
  uint32_t moonWrittenOffset = 0;
  int moonWritesSkippedOrFailed = 0;
  // Skip/failure reasons for the result screen, by MoonWriteOutcome.
  int moonReasonModelMismatch = 0;
  int moonReasonBehindGuard = 0;
  int moonReasonPutFailed = 0;
  int moonReasonOther = 0;  // not-compact / book load / serialize
  std::vector<Entry> appliedStates;
  for (const Entry& entry : merged) {
    if (!entry.fromRemote || entry.localPath.empty()) continue;
    const Entry* localEntry = findByKey(local, keyOf(entry));
    if (!localEntry) continue;
    if (localEntry->percentX100 == entry.percentX100 && localEntry->spine == entry.spine &&
        localEntry->page == entry.page) {
      LOG_DBG("SYNC", "Apply %s skipped: already at percent=%d spine=%d page=%d", entry.file.c_str(),
              entry.percentX100, entry.spine, entry.page);
      continue;  // already there
    }
    Entry applied;
    if (applyRemote(entry, *localEntry, applied)) {
      ++result.appliedBooks;
      if (entry.fromMoon) ++moonImportsApplied;
      appliedStates.push_back(std::move(applied));
    } else {
      LOG_ERR("SYNC", "Could not apply remote progress for %s percent=%d spine=%d fromMoon=%d localSpine=%d",
              entry.file.c_str(), entry.percentX100, entry.spine, entry.fromMoon ? 1 : 0, localEntry->spine);
    }
  }

  // 3b. Moon+ write-back, BEFORE the progress.json upload: only files
  // the plan marked WriteLocal (reader furthest for that file).
  // Same-place and phone-ahead files are never touched, so syncing
  // without reading cannot pull the phone back, and a
  // behind/degraded local position cannot overwrite it.
  // writeMoonPosition additionally refuses a written percent behind
  // the phone's (chapter-model guard) and verifies by read-back.
  // Never creates a .po: only files fetchMoonPositions matched to a
  // local book are written. v3.11 ran this after the json PUT and
  // returned early when that PUT failed, so a json-side failure
  // (missing samos/ folder, auth, transport) silently blocked the
  // phone update while the import direction -- applied in step 3,
  // before the PUT -- still appeared to work.
  int moonWriteFailureStatus = 0;
  for (size_t i = 0; i < moonFiles.size(); ++i) {
    if (!moonFiles[i].fetched || !moonWrite[i]) continue;
    const MoonFile& moon = moonFiles[i];
    // Same furthest-copy rule as the plan loop: writing the first
    // match could stamp a stale duplicate's position over the phone
    // while the copy being read sits chapters ahead.
    std::vector<int> percents;
    std::vector<char> matchFlags;
    percents.reserve(local.size());
    matchFlags.reserve(local.size());
    for (const Entry& candidate : local) {
      percents.push_back(candidate.percentX100);
      matchFlags.push_back(moonFileMatches(moon.name, candidate) ? 1 : 0);
    }
    const int localIndex =
        moon_po::furthestCandidateIndex(percents.data(), matchFlags.data(), static_cast<int>(local.size()));
    if (localIndex < 0) continue;
    const Entry* localEntry = &local[static_cast<size_t>(localIndex)];
    moon_po::Position written;
    int httpStatus = 0;
    MoonWriteOutcome outcome = MoonWriteOutcome::ModelMismatch;
    if (writeMoonPosition(moon, *localEntry, localEntry->moonCalibration, written, httpStatus, outcome)) {
      // Counted separately from appliedBooks (local updates): the
      // upload/local numbers must not masquerade as phone writes.
      ++moonWritesVerified;
      if (moonWrittenChapter < 0) {
        moonWrittenChapter = written.chapter;
        moonWrittenPercentX100 = written.percentX100;
        moonWrittenOffset = written.offset;
      }
      // Verified same place now: refresh the calibration pair to
      // (local estimate, written Moon+ percent). A failed/skipped
      // write leaves the pair frozen so the segment retries.
      for (Entry& candidate : merged) {
        if (candidate.localPath == localEntry->localPath) {
          candidate.moonCalibration =
              moon_po::Calibration{localEntry->percentX100, written.percentX100};
          LOG_DBG("SYNC", "Moon+ calibration updated (write) %s baseLocal=%d baseMoon=%d drift=%d",
                  candidate.file.c_str(), localEntry->percentX100, written.percentX100,
                  candidate.moonCalibration.driftX100());
          break;
        }
      }
    } else {
      ++moonWritesSkippedOrFailed;
      switch (outcome) {
        case MoonWriteOutcome::ModelMismatch: ++moonReasonModelMismatch; break;
        case MoonWriteOutcome::BehindGuard: ++moonReasonBehindGuard; break;
        case MoonWriteOutcome::PutFailed: ++moonReasonPutFailed; break;
        default: ++moonReasonOther; break;
      }
      LOG_ERR("SYNC", "Moon+ write-back failed for %s local percent=%d moon percent=%d status=%d outcome=%d",
              moon.name.c_str(), localEntry->percentX100, moon.entry.percentX100, httpStatus,
              static_cast<int>(outcome));
      // Guard/model skips are deliberate protection and do not fail
      // the whole sync, but they are no longer silent: the reason is
      // counted into result.moonStatus below. A transport/read-back
      // failure additionally surfaces as the sync error at the end.
      if (httpStatus != 0 && moonWriteFailureStatus == 0) moonWriteFailureStatus = httpStatus;
    }
  }

  // Moon+ result line for the sync screen, built before the json
  // upload so even a json-side failure still reports the phone
  // write-back state. Upload/local-update numbers stay separate.
  result.moonMatchedFiles = static_cast<uint16_t>(moonFiles.size());
  result.moonWrittenBooks = static_cast<uint16_t>(moonWritesVerified);
  result.moonImportedBooks = static_cast<uint16_t>(moonImportsApplied);
  {
    int fetchFailed = 0;
    int importDecisions = 0;
    int samePlace = 0;
    int undecided = 0;
    for (size_t i = 0; i < moonFiles.size(); ++i) {
      if (!moonFiles[i].fetched) {
        ++fetchFailed;
      } else if (moonDecision[i] == static_cast<int>(moon_po::SyncDecision::ImportMoon)) {
        ++importDecisions;
      } else if (moonDecision[i] == static_cast<int>(moon_po::SyncDecision::SamePlace)) {
        ++samePlace;
      } else if (moonDecision[i] < 0) {
        ++undecided;
      }
    }
    char buffer[256];
    if (moonFiles.empty()) {
      result.moonStatus = "靜讀天下：未配對（雲端無對應 .po）";
    } else {
      snprintf(buffer, sizeof(buffer), "靜讀天下：配對 %u 檔，寫回 %d 本",
               static_cast<unsigned>(moonFiles.size()), moonWritesVerified);
      result.moonStatus = buffer;
      if (moonWritesVerified > 0 && moonWrittenChapter >= 0) {
        snprintf(buffer, sizeof(buffer), "；寫回章節 %d・%d.%02d%%・偏移 %u", moonWrittenChapter,
                 moonWrittenPercentX100 / 100, moonWrittenPercentX100 % 100,
                 static_cast<unsigned>(moonWrittenOffset));
        result.moonStatus += buffer;
        if (moonWritesVerified > 1) result.moonStatus += " 等";
      }
      const auto addReason = [&result, &buffer](const char* label, const int count) {
        if (count <= 0) return;
        snprintf(buffer, sizeof(buffer), "；%s %d", label, count);
        result.moonStatus += buffer;
      };
      addReason("模型不合未寫（避免寫壞）", moonReasonModelMismatch);
      addReason("護欄擋下（會倒退）", moonReasonBehindGuard);
      if (moonReasonPutFailed > 0) {
        if (moonWriteFailureStatus > 0) {
          snprintf(buffer, sizeof(buffer), "；PUT 失敗（HTTP %d）%d", moonWriteFailureStatus,
                   moonReasonPutFailed);
        } else {
          snprintf(buffer, sizeof(buffer), "；PUT 失敗（網路）%d", moonReasonPutFailed);
        }
        result.moonStatus += buffer;
      }
      addReason("格式/載入問題未寫", moonReasonOther);
      addReason(".po 下載失敗", fetchFailed);
      addReason("決策匯入（手機較前）", importDecisions);
      addReason("同位置未寫", samePlace);
      addReason("未決策", undecided);
    }
    LOG_DBG("SYNC", "Moon+ status: %s", result.moonStatus.c_str());
  }

  // 4. Upload the merged file, creating samos/ when the server says the
  // parent collection is missing (404/409 on PUT).
  const std::string body = serializeMerged(merged);
  HttpResult put = request("PUT", fileUrl, body);
  if (put.status == 404 || put.status == 409) {
    const HttpResult mkcol = request("MKCOL", SAM_WEBDAV_STORE.progressFolderUrl() + "/");
    LOG_DBG("SYNC", "MKCOL samos/ -> %d", mkcol.status);
    if (mkcol.status == 201 || mkcol.status == 405 || mkcol.status == 301) {
      put = request("PUT", fileUrl, body);
    } else {
      put = mkcol;
    }
  }
  result.httpCode = put.status;
  if (put.status == 401 || put.status == 403) {
    result.error = Error::Auth;
    return result;
  }
  if (put.status < 0) {
    result.error = Error::Network;
    return result;
  }
  if (put.status < 200 || put.status >= 300) {
    result.error = Error::Http;
    return result;
  }
  result.uploadedBooks = static_cast<uint16_t>(merged.size());

  // 5. Snapshot for the next sync's progress.json timestamps: the
  // merged positions, with applied remote positions substituted as
  // collectLocal will read them back. The Moon+ decision does not
  // consult the snapshot, so a failed import/write needs no evidence
  // preservation -- next sync re-decides from the actual positions.
  State next;
  next.lastSyncAt = nowUnix();
  next.books = merged;
  for (Entry& book : next.books) {
    const Entry* localEntry = findSnapshot(local, book);
    const Entry* applied = findSnapshot(appliedStates, book);
    if (localEntry) {
      book.title = localEntry->title;
      book.file = localEntry->file;
      book.spineCount = localEntry->spineCount;
    }
    if (applied) {
      // Snapshot percent in LOCAL scale: collectLocal's identity
      // read-back (not yet opened since the apply) returns this
      // percent as the local estimate, and the calibrated decision
      // compares it against moonPercent - drift. Storing Moon+'s
      // percent here would read as a local lead of exactly the drift
      // and write the phone forward by that much on an idle sync.
      book.percentX100 = applied->moonCalibration.valid() ? applied->moonCalibration.baseLocalPercentX100
                                                           : applied->percentX100;
      book.spine = applied->spine;
      book.page = applied->page;
      book.hasVisibleOffset = applied->hasVisibleOffset;
      book.visibleOffset = applied->visibleOffset;
      book.updatedAt = applied->updatedAt;
      if (applied->moonCalibration.valid()) book.moonCalibration = applied->moonCalibration;
    }
  }
  // Carry snapshots for books absent from this sync (collect skipped
  // it, or it left the recent list) instead of dropping them.
  for (const Entry& known : state.books) {
    if (next.books.size() >= kMaxBooks) break;
    if (!findSnapshot(next.books, known)) {
      LOG_DBG("SYNC", "Snapshot %s carried over (absent this sync)", known.file.c_str());
      next.books.push_back(known);
    }
  }
  if (!saveState(next)) LOG_ERR("SYNC", "Could not save sync state");
  cachedLastSyncAt = next.lastSyncAt;
  lastSyncLoaded = true;
  LOG_DBG("SYNC",
          "Moon+ summary matched=%u importsApplied=%d writesVerified=%d writesSkippedOrFailed=%d "
          "uploadedBooks=%u appliedBooks=%u",
          static_cast<unsigned>(moonFiles.size()), moonImportsApplied, moonWritesVerified,
          moonWritesSkippedOrFailed, static_cast<unsigned>(result.uploadedBooks),
          static_cast<unsigned>(result.appliedBooks));
  if (moonWriteFailureStatus != 0 && result.error == Error::Ok) {
    // The phone file did not verifiably move; say so (the user can
    // retry) instead of the v3.11 false success. Everything else
    // above already completed, including the snapshot.
    result.error = moonWriteFailureStatus < 0 ? Error::Network : Error::Http;
    result.httpCode = moonWriteFailureStatus;
  }
  return result;
}

}  // namespace sam::progress_sync
#endif  // SAMOS_PRODUCT
