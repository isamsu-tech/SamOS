#pragma once
#ifdef SAMOS_PRODUCT
// Moon+ Reader (靜讀天下) ".po" reading-position format, pure helpers with no
// Arduino/HAL dependencies so host tests can exercise them directly
// (test/moon_po_sync).
//
// Compact form, one line (real device sample 2026-12-20, TXT book:
// "1685722166545*0@0#1923202:27.87%" -- 32 bytes, two-decimal percent,
// NO trailing newline, chapter 0 with a whole-book character offset
// for TXT; earlier revisions of this comment claimed a trailing
// newline the sample does not have, and serialize() added one --
// write-back now preserves the fetched file's exact ending):
//   <stamp>*<chapter>@<sub>#<offset>:<percent>%
//
// Field meanings (reverse engineered from real files; Moon+ publishes no
// spec -- see the MoonSync calibre plugin's docs/how-it-works.md, which
// compared many real .po files against their EPUBs):
//   stamp    13-digit number, the SAME for every book written by one
//            Moon+ installation. It identifies the device/install, it is
//            NOT the save time. Treating it as a timestamp (the v3.5 bug)
//            made every Moon+ position look years old, so it never won a
//            merge; rewriting it with the current time on write-back
//            changed the file's identity and Moon+ discarded the position.
//            Preserve it verbatim; recency comes from the WebDAV file's
//            modification time (PROPFIND getlastmodified / Last-Modified).
//   chapter  Moon+'s chapter index. For EPUB it counts the chapters Moon+
//            splits the book into (spine files, split further at some TOC
//            anchors); for TXT its own detected chapters. It is NOT
//            guaranteed to equal a spine index or a TOC index, so callers
//            must validate the mapping against the percent before writing.
//   sub      Always 0 in observed files; preserved verbatim.
//   offset   Character offset into that chapter's body text (top of the
//            page on screen). Font/screen independent.
//   percent  Whole-book progress Moon+ displays, one decimal. It is
//            derived from chapter+offset, so a written file must keep the
//            three consistent: chapter start (#0) pairs with the
//            chapter-start percent, not a mid-chapter percent.
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace sam::moon_po {

struct Position {
  std::string stamp;     // device/install id, preserved verbatim (not a time)
  int chapter = -1;
  int sub = 0;
  uint32_t offset = 0;   // character offset into the chapter's text
  int percentX100 = 0;   // 0..10000
  bool compact = false;  // false for the key=value variant (read-only here)
  int percentDecimals = 2;  // decimals Moon+ wrote; preserved on write-back
  bool trailingNewline = false;  // exact ending Moon+ wrote; preserved verbatim
};

namespace detail {

inline bool parseUint(const char*& p, unsigned long long& out) {
  if (!std::isdigit(static_cast<unsigned char>(*p))) return false;
  out = 0;
  while (std::isdigit(static_cast<unsigned char>(*p))) {
    out = out * 10 + static_cast<unsigned>(*p - '0');
    if (out > 0xFFFFFFFFULL * 1000ULL) return false;  // far beyond any field
    ++p;
  }
  return true;
}

inline int clampPercentX100(const double percent) {
  if (!(percent >= 0.0)) return -1;
  const int value = static_cast<int>(percent * 100.0 + 0.5);
  return value > 10000 ? 10000 : value;
}

}  // namespace detail

// Strict compact parse: the whole body (modulo surrounding whitespace) must
// be stamp*chapter@sub#offset:percent%. Anything else is rejected rather
// than guessed at -- a half-parsed locator applied to a book is worse than
// no sync for that book.
inline bool parseCompact(const std::string& body, Position& out) {
  const char* p = body.c_str();
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
  const char* stampBegin = p;
  unsigned long long stamp = 0;
  if (!detail::parseUint(p, stamp) || *p != '*') return false;
  std::string stampText(stampBegin, static_cast<size_t>(p - stampBegin));
  ++p;
  unsigned long long chapter = 0, sub = 0, offset = 0;
  if (!detail::parseUint(p, chapter) || *p != '@') return false;
  ++p;
  if (!detail::parseUint(p, sub) || *p != '#') return false;
  ++p;
  if (!detail::parseUint(p, offset) || *p != ':') return false;
  ++p;
  if (!std::isdigit(static_cast<unsigned char>(*p))) return false;
  const char* percentBegin = p;
  char* end = nullptr;
  const double percent = std::strtod(p, &end);
  if (!end || *end != '%') return false;
  p = end + 1;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
  if (*p != '\0') return false;
  const int percentX100 = detail::clampPercentX100(percent);
  if (percentX100 < 0 || chapter > 1000000 || offset > 0xFFFFFFFFULL) return false;
  int percentDecimals = 0;
  for (const char* q = percentBegin; q < end; ++q) {
    if (*q == '.') percentDecimals = static_cast<int>(end - q - 1);
  }
  out.stamp = std::move(stampText);
  out.chapter = static_cast<int>(chapter);
  out.sub = static_cast<int>(sub);
  out.offset = static_cast<uint32_t>(offset);
  out.percentX100 = percentX100;
  out.compact = true;
  out.percentDecimals = percentDecimals;
  out.trailingNewline = !body.empty() && body.back() == '\n';
  return true;
}

// Key=value variant seen in some exports (percent=, chapterIndex=, ...).
// Parsed for download only: it carries no stamp, so SamOS never writes it
// back in compact form over a file Moon+ may read differently.
inline bool parseKeyValue(const std::string& body, Position& out) {
  double percent = -1.0;
  int chapter = -1;
  size_t pos = 0;
  while (pos < body.size()) {
    const size_t eol = body.find('\n', pos);
    const std::string line = body.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
    const size_t eq = line.find('=');
    if (eq != std::string::npos) {
      const std::string key = line.substr(0, eq);
      const std::string value = line.substr(eq + 1);
      if (key == "percent") percent = std::atof(value.c_str());
      if (key == "chapterIndex") chapter = std::atoi(value.c_str());
    }
    if (eol == std::string::npos) break;
    pos = eol + 1;
  }
  const int percentX100 = detail::clampPercentX100(percent);
  if (percentX100 < 0) return false;
  out = Position{};
  out.chapter = chapter;
  out.percentX100 = percentX100;
  out.compact = false;
  return true;
}

inline bool parse(const std::string& body, Position& out) {
  const size_t first = body.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return false;
  if (std::isdigit(static_cast<unsigned char>(body[first]))) return parseCompact(body, out);
  return parseKeyValue(body, out);
}

// Serialize exactly in Moon+'s shape: stamp verbatim, percent with the
// same decimals Moon+ wrote (real TXT sample: two), and the same file
// ending (the real sample has NO trailing newline; a file Moon+ wrote
// with one keeps it). Byte-shape fidelity removes one unknown from
// Moon+'s acceptance of a written file. Returns "" when there is no
// stamp to preserve -- inventing one is what broke write-back in
// v3.5, so callers must skip the write instead.
inline std::string serialize(const Position& pos) {
  if (pos.stamp.empty() || pos.chapter < 0) return {};
  char tail[64];
  if (pos.percentX100 >= 10000) {  // observed Moon+ form at the end of a book
    std::snprintf(tail, sizeof(tail), "*%d@%d#%u:100%%", pos.chapter, pos.sub,
                  static_cast<unsigned>(pos.offset));
  } else if (pos.percentDecimals >= 2) {
    std::snprintf(tail, sizeof(tail), "*%d@%d#%u:%d.%02d%%", pos.chapter, pos.sub,
                  static_cast<unsigned>(pos.offset), pos.percentX100 / 100, pos.percentX100 % 100);
  } else if (pos.percentDecimals == 1) {
    const int percentX10 = (pos.percentX100 + 5) / 10;
    std::snprintf(tail, sizeof(tail), "*%d@%d#%u:%d.%d%%", pos.chapter, pos.sub,
                  static_cast<unsigned>(pos.offset), percentX10 / 10, percentX10 % 10);
  } else {
    std::snprintf(tail, sizeof(tail), "*%d@%d#%u:%d%%", pos.chapter, pos.sub,
                  static_cast<unsigned>(pos.offset), (pos.percentX100 + 50) / 100);
  }
  std::string body = pos.stamp + tail;
  if (pos.trailingNewline) body.push_back('\n');
  return body;
}

// Percent arithmetic on book byte sizes. On the ESP32 size_t is 32-bit,
// so the natural expressions overflow for any real book:
// cumulativeBytes * 10000 wraps once cumulativeBytes passes ~429 KB, and
// percentX100 * bookBytes wraps for a multi-MB book at any mid-book
// percent. The wrapped target/range then lands the reader in an early
// chapter (real-device report: phone at chapter 1510, reader opened at
// chapter 46) and makes write-back chapter validation reject every
// model, so the .po is never written and the phone falls back to its
// last upload. All such math must go through these uint64 helpers;
// host tests pin the 32-bit-overflow cases explicitly because host
// size_t is 64-bit and would not reproduce the wrap.
inline int percentX100Of(const uint32_t part, const uint32_t whole) {
  if (whole == 0) return 0;
  const uint64_t value = static_cast<uint64_t>(part) * 10000 / whole;
  return value > 10000 ? 10000 : static_cast<int>(value);
}

inline uint32_t targetForPercentX100(const int percentX100, const uint32_t whole) {
  if (percentX100 <= 0 || whole == 0) return 0;
  if (percentX100 >= 10000) return whole;
  return static_cast<uint32_t>(static_cast<uint64_t>(percentX100) * whole / 10000);
}

// First spine whose cumulative size passes the percent target -- the
// spine holding that share of the book. `cumulativeAt(i)` returns the
// cumulative byte size through spine i. Returns count-1 when the target
// is at/past the end (callers handle the finished marker separately),
// -1 for an empty book.
template <typename CumulativeAt>
inline int spineIndexForPercent(const int count, const int percentX100, const uint32_t bookSize,
                                CumulativeAt&& cumulativeAt) {
  if (count <= 0 || bookSize == 0) return -1;
  const uint32_t target = targetForPercentX100(percentX100, bookSize);
  for (int i = 0; i < count; ++i) {
    if (cumulativeAt(i) > target) return i;
  }
  return count - 1;
}

// TXT whole-book model (real .po sample: chapter 0, offset = character
// count from book start): convert Moon+'s whole-book character offset
// to an offset inside the spine SamOS picked by percent. Total
// characters come from Moon+'s own offset/percent pair; characters
// before the spine use the spine's exact byte ratio (not a percent
// rounded to 0.01%, which alone could shift the landing by hundreds
// of characters in a large book).
inline uint32_t wholeBookInSpineOffset(const uint32_t moonOffset, const int moonPercentX100,
                                       const uint32_t spineStartBytes, const uint32_t bookBytes) {
  if (moonOffset == 0 || spineStartBytes == 0 || bookBytes == 0 || moonPercentX100 <= 0) {
    return spineStartBytes == 0 ? moonOffset : 0;
  }
  const uint64_t totalChars = static_cast<uint64_t>(moonOffset) * 10000 / moonPercentX100;
  const uint64_t charsBefore = totalChars * spineStartBytes / bookBytes;
  return moonOffset > charsBefore ? static_cast<uint32_t>(moonOffset - charsBefore) : 0;
}

// --- sync decision -----------------------------------------------------------
// CrossPoint/RickyOS KOReader smart sync (lib/KOReaderSync/
// ProgressComparison.cpp, KOReaderSyncActivity::performSync) decides by
// POSITION, not by time and not by movement since a snapshot: the
// furthest position wins, equal positions do nothing, and the client
// does not even send a timestamp. SamOS v3.5-v3.10 instead layered
// snapshot/movement/echo gates on top of timestamp comparison, and on
// the real device both directions stopped updating (phone segment never
// imported; phone fell back to chapter 1) -- every gate is a place a
// genuine segment can be judged "not proven" and dropped, and the
// timestamps it compared are unreliable here (progress.bin's mtime is
// refreshed by opening the book / menu-save without reading; the .po
// mtime is the phone's upload time on the server's clock).
//
// So the Moon+ decision is the CrossPoint one, reduced to the one
// position measure both sides always carry: whole-book percent.
//   moon ahead  -> import the phone position (apply it locally)
//   local ahead -> write the local position into the existing .po
//   same place  -> touch nothing on either side
// This is stateless: a segment too small to cross the epsilon is not
// consumed, it simply remains the furthest position and syncs after
// further reading -- no snapshot can eat the evidence. It also makes
// the historical disasters structurally impossible: a behind position
// (unmoved, chapter-start-degraded, or 0% read-back) is never written
// over the phone, and a stale phone position is never imported over
// newer local reading. The known trade-off, shared with KOReader smart
// sync: deliberately reading BACKWARD on one side does not propagate;
// the furthest position wins and pulls that side forward again.
//
// Epsilon, asymmetric since v3.12 (uncalibrated fallback below). The
// two percents are not measured the same way: Moon+'s percent comes
// from its own rendered layout, the local one is a byte-ratio
// estimate (spine source bytes + page fraction). The MoonSync
// calibre plugin's reverse-engineering notes (docs/how-it-works.md,
// comparing many real .po files against their EPUBs) put Moon+'s
// percent typically 0.3 to 3.5 PERCENT POINTS away from a text-based
// percentage -- 30 to 350 in the x100 units used here, not the 1-2
// x100 points v3.11/v3.12 assumed. One chapter of a 3000-chapter TXT
// is ~3 x100 points, so when Moon+'s percent runs ahead of the local
// estimate at the same place (drift lag), a reader segment of a
// chapter or a few never makes the local estimate exceed the raw
// Moon+ percent: the write decision never triggers, and worse, the
// raw comparison reads as "phone ahead", so sync re-imports the
// phone's older place over the reader's new reading. The import
// direction keeps working precisely because the same drift inflates
// the phone's lead. That asymmetry -- phone -> reader works,
// reader -> phone stays at the phone's last upload, in both v3.11
// (symmetric epsilon) and v3.12 (write epsilon 0, per-file plan,
// href PUT + read-back, write before json) -- is the signature of
// drift larger than the reader segment, not of a transport failure:
// none of the v3.12 fixes changed the comparison scale.
//
// Fix (v3.13): calibrate the two scales against each other at a
// known same place. Whenever a transfer verifiably lands both sides
// at one place -- an import apply, or a write-back whose read-back
// matched -- record the pair (localEstimatePercent, moonPercent) for
// that place in the sync state. Their difference is the local drift;
// later decisions compare the local estimate against
// moonPercent - drift (the phone position expressed in local scale),
// and a written percent is localPercent + drift (the reader position
// expressed in Moon+'s scale, so the phone moves forward by exactly
// the reader segment and the written offset/percent pair stays
// consistent with the file's existing ratio). The pair is FROZEN
// between verified transfers: a same-place sync must not refresh it
// from current positions, or sub-epsilon segments would be absorbed
// into the drift one sync at a time and never transfer (the
// evidence-eating failure of the v3.5-v3.10 snapshots, which
// advanced whether or not a transfer happened). With the pair
// frozen, sub-epsilon reading on either side accumulates against it
// and transfers once it crosses the epsilon. A failed/skipped
// transfer leaves the pair untouched, so the next sync retries from
// the same evidence. Before any calibration exists (first sync for
// a book), the v3.12 raw comparison is the fallback; the first
// import or same-place sync establishes the pair.
constexpr int kSamePlaceEpsilonX100 = 2;  // 0.02%: same-place band, both sides when calibrated
constexpr int kWriteEpsilonX100 = 0;      // uncalibrated fallback: any estimated lead writes
// Sanity bound for a learned drift: MoonSync observed up to 3.5
// percent points; beyond 5 the pair almost certainly came from a
// mismatched book/edition, so clamp rather than trust it whole.
constexpr int kMaxDriftX100 = 500;

enum class SyncDecision : uint8_t {
  SamePlace,   // positions agree: import nothing, write nothing
  ImportMoon,  // phone is furthest: apply its position locally
  WriteLocal,  // reader is furthest: write its position into the .po
};

inline const char* syncDecisionName(const SyncDecision decision) {
  switch (decision) {
    case SyncDecision::SamePlace: return "same-place";
    case SyncDecision::ImportMoon: return "import-moon";
    case SyncDecision::WriteLocal: return "write-local";
  }
  return "?";
}

inline SyncDecision decideSync(const int localPercentX100, const int moonPercentX100) {
  if (moonPercentX100 > localPercentX100 + kSamePlaceEpsilonX100) return SyncDecision::ImportMoon;
  if (localPercentX100 > moonPercentX100 + kWriteEpsilonX100) return SyncDecision::WriteLocal;
  return SyncDecision::SamePlace;
}

// One known same place in both scales. baseLocal/baseMoon < 0 means
// "no calibration yet" (first sync, or state written by <= v3.12).
struct Calibration {
  int baseLocalPercentX100 = -1;
  int baseMoonPercentX100 = -1;
  bool valid() const {
    return baseLocalPercentX100 >= 0 && baseLocalPercentX100 <= 10000 && baseMoonPercentX100 >= 0 &&
           baseMoonPercentX100 <= 10000;
  }
  // Moon+ percent minus local estimate at the same place, clamped.
  int driftX100() const {
    if (!valid()) return 0;
    const int drift = baseMoonPercentX100 - baseLocalPercentX100;
    return drift > kMaxDriftX100 ? kMaxDriftX100 : (drift < -kMaxDriftX100 ? -kMaxDriftX100 : drift);
  }
};

// Decision with calibration: compare in ONE scale. The phone
// position in local scale is moonPercent - drift; a reader segment
// past the same-place band writes, a phone segment past it imports,
// idle at the calibrated place does neither -- including the case
// that defeated v3.11/v3.12, where the raw Moon+ percent sits a
// whole percent ahead of the local estimate at the same place.
// Uncalibrated books keep the raw v3.12 comparison.
inline SyncDecision decideSyncCalibrated(const int localPercentX100, const int moonPercentX100,
                                         const Calibration& calibration) {
  if (!calibration.valid()) return decideSync(localPercentX100, moonPercentX100);
  const int moonInLocalScale = moonPercentX100 - calibration.driftX100();
  if (moonInLocalScale > localPercentX100 + kSamePlaceEpsilonX100) return SyncDecision::ImportMoon;
  if (localPercentX100 > moonInLocalScale + kSamePlaceEpsilonX100) return SyncDecision::WriteLocal;
  return SyncDecision::SamePlace;
}

// The percent to write into the .po for a local position: the reader
// place expressed in Moon+'s scale. With drift lag (Moon+ percent
// ahead at the same place) this is ahead of the local estimate, so
// the phone's displayed percent advances by the reader segment from
// its own last upload instead of landing behind it.
inline int writtenPercentFor(const int localPercentX100, const Calibration& calibration) {
  const int written = localPercentX100 + (calibration.valid() ? calibration.driftX100() : 0);
  return written < 0 ? 0 : (written > 10000 ? 10000 : written);
}

// Local byte-ratio estimate of a place inside a spine, for the
// calibration pair captured when an import lands there: spine-start
// byte ratio (independent of Moon+'s percent) plus the in-spine
// character offset converted at the book's average bytes/character
// (bookBytes / totalCharsEst, where totalCharsEst comes from Moon+'s
// own offset/percent pair; its bias shifts only the small in-spine
// term). uint64 throughout (32-bit products wrap on real books).
inline int localEstimatePercentX100(const uint32_t spineStartBytes, const uint32_t inSpineOffsetChars,
                                    const uint64_t totalCharsEst, const uint32_t bookBytes) {
  if (bookBytes == 0) return 0;
  uint64_t positionBytes = spineStartBytes;
  if (totalCharsEst > 0 && inSpineOffsetChars > 0) {
    positionBytes += static_cast<uint64_t>(inSpineOffsetChars) * bookBytes / totalCharsEst;
  }
  if (positionBytes > bookBytes) positionBytes = bookBytes;
  return percentX100Of(static_cast<uint32_t>(positionBytes), bookBytes);
}

// Plan one book against every .po file that matches it. More than one
// file can match (the same title as .txt.po and .epub.po, or a
// "Title - Author" file beside a "<book file>" file from a different
// import), and only one of them is the file the phone actually reads.
// v3.11 decided per file but keyed the decision by book and read back
// the FIRST file's decision for every file, so a duplicate whose
// percent sat within epsilon of the local percent shadowed the
// phone's file: the write loop skipped both and the phone never
// moved, while import still worked because the phone's file was
// decided (and applied) on its own turn. The plan is per file:
//   - importIndex: the furthest phone file, when it is ahead -- that
//     one position is applied locally, once;
//   - perFile[i] == WriteLocal: write the local position into file i.
// Writes are suppressed while importing: the local position is about
// to be replaced by the phone's, so stamping the old local place into
// a behind duplicate would only have to be overwritten next sync.
struct SyncPlan {
  int importIndex = -1;
  // Parallel to the moonPercents passed in; filled by planSync. A
  // fixed cap keeps this allocation-free on device (a book matching
  // more .po files than this is a broken cache folder, and the caller
  // logs it); entries past the cap stay SamePlace.
  static constexpr int kMaxFiles = 8;
  SyncDecision perFile[kMaxFiles] = {};
  int fileCount = 0;
};

inline SyncPlan planSyncCalibrated(const int localPercentX100, const int* moonPercentsX100, const int fileCount,
                                   const Calibration& calibration) {
  SyncPlan plan;
  plan.fileCount = fileCount < 0 ? 0 : (fileCount > SyncPlan::kMaxFiles ? SyncPlan::kMaxFiles : fileCount);
  int furthestPercent = -1;
  for (int i = 0; i < plan.fileCount; ++i) {
    plan.perFile[i] = decideSyncCalibrated(localPercentX100, moonPercentsX100[i], calibration);
    if (plan.perFile[i] == SyncDecision::ImportMoon && moonPercentsX100[i] > furthestPercent) {
      furthestPercent = moonPercentsX100[i];
      plan.importIndex = i;
    }
  }
  if (plan.importIndex >= 0) {
    for (int i = 0; i < plan.fileCount; ++i) {
      if (plan.perFile[i] == SyncDecision::WriteLocal) plan.perFile[i] = SyncDecision::SamePlace;
    }
  }
  return plan;
}

inline SyncPlan planSync(const int localPercentX100, const int* moonPercentsX100, const int fileCount) {
  return planSyncCalibrated(localPercentX100, moonPercentsX100, fileCount, Calibration{});
}

// A written .po must never move the phone backward. The chapter-model
// write path can produce a chapter-start percent well behind the local
// percent (offset unknown inside the chapter); if that percent is
// behind the phone's current percent, writing it would pull the phone
// back -- in the worst case (wrong model, chapter 0) to the book
// start. Such a write is skipped instead: not writing leaves the phone
// where it was, which is always recoverable by reading/syncing again.
inline bool writtenPercentAcceptable(const int writtenPercentX100, const int moonPercentX100) {
  return writtenPercentX100 >= moonPercentX100 - kSamePlaceEpsilonX100;
}

// --- write-back shape: never write an unvalidated chapter number -----
// Real-device evidence 2026-12-21 (v3.15): the phone's own .po for a
// TXT book is the whole-book shape "1685722166545*0@0#1923202:27.87%"
// (chapter 0, whole-book character offset, percent). The v3.15 sync
// wrote "1685722166545*1492@0#698:49.99%" into it and the phone
// discarded the position and opened at chapter 1: chapter 1492 is a
// SamOS-side chapter/spine index, offset 698 is spine-local, and
// neither belongs to Moon+'s whole-book TXT numbering, so the trio
// was mutually inconsistent in Moon+'s scale. Two defects combined:
// the whole-book branch required the LOCAL copy to be TXT (a local
// EPUB copy of a phone TXT book fell through to chapter models), and
// the v3.14/v3.15 model-mismatch fallback then wrote the unvalidated
// local chapter anyway. The fallback is removed: when no chapter
// model validates against Moon+'s own percent, write nothing and say
// so on screen -- a skipped write leaves the phone where it was,
// a wrong chapter destroys its position.
//
// The write shape follows the .po FILENAME / book type, never the
// existing content: a ".txt.po"/".md.po" is Moon+'s TXT whole-book
// shape (chapter 0 + whole-book offset + percent) and an ".epub.po"
// uses the chapter model; a name with no book extension follows the
// local copy's type. v3.16 instead required chapter 0 + offset > 0 in
// the existing file, so once v3.15 had written chapter 1492 into the
// cloud .txt.po, v3.16 misread the poisoned file as a chapter-model
// book and wrote chapter 1519 / offset 236 / 50.85% -- phone back to
// chapter 1 again (real-device 2026-12-21). Content the firmware
// itself may have corrupted must not decide the shape; the filename
// cannot be poisoned by a bad write.
inline bool poNameEndsWith(const std::string& poName, const char* suffix) {
  std::string lower;
  lower.reserve(poName.size());
  for (const unsigned char c : poName) lower.push_back(static_cast<char>(std::tolower(c)));
  const size_t len = std::strlen(suffix);
  return lower.size() > len && lower.compare(lower.size() - len, len, suffix) == 0;
}

inline bool poNameIsTxtBook(const std::string& poName) {
  return poNameEndsWith(poName, ".txt.po") || poNameEndsWith(poName, ".md.po");
}

inline bool poNameIsEpubBook(const std::string& poName) { return poNameEndsWith(poName, ".epub.po"); }

inline bool isWholeBookTxtShape(const std::string& poName, const bool localIsTxt, const Position& pos) {
  if (!pos.compact) return false;
  if (poNameIsTxtBook(poName)) return true;
  if (poNameIsEpubBook(poName)) return false;
  return localIsTxt;
}

// A chapter-model write must keep chapter/offset/percent mutually
// consistent in the local scale before drift is applied: percent
// inside the chapter's percent range, and a chapter-start write
// (offset 0) paired with the chapter-start percent. A local percent
// read back outside its chapter's range (degraded progress) fails
// this; the caller then degrades to chapter start or skips, never
// writes the inconsistent trio Moon+ discards.
inline bool writtenTrioConsistent(const int chapterStartX100, const int chapterEndX100,
                                  const int percentX100, const uint32_t offset) {
  if (chapterStartX100 < 0 || chapterEndX100 < chapterStartX100) return false;
  if (offset == 0) return percentX100 >= chapterStartX100 - kSamePlaceEpsilonX100 &&
                           percentX100 <= chapterStartX100 + kSamePlaceEpsilonX100;
  return percentX100 >= chapterStartX100 - kSamePlaceEpsilonX100 &&
         percentX100 <= chapterEndX100 + kSamePlaceEpsilonX100;
}

// Which local copy of a book speaks for a matched .po file when more
// than one local entry matches it (same title as TXT and EPUB, a
// stale duplicate beside the copy actually being read). The furthest
// position wins -- the same rule as the sync decision itself. Taking
// the FIRST match let a stale copy sitting just ahead of the phone
// claim the file: the plan decided WriteLocal on its percent, the
// model check failed, and the copy at chapter 2319 was never
// consulted, so the phone stayed at chapter 1470. Ties keep the
// earliest entry. Returns -1 when nothing matches.
inline int furthestCandidateIndex(const int* percentsX100, const char* matches, const int count) {
  int best = -1;
  for (int i = 0; i < count; ++i) {
    if (!matches[i]) continue;
    if (best < 0 || percentsX100[i] > percentsX100[best]) best = i;
  }
  return best;
}

// Whole-book TXT write-back arithmetic (real .po shape: chapter 0,
// offset = character count from book start). Moon+'s own offset/percent
// pair implies the book's total character count; the local whole-book
// offset is that total scaled by the local percent, so offset and
// percent in the written file stay mutually consistent. uint64
// throughout: totalChars * percentX100 overflows 32 bits for any real
// book (see the percent-math note above).
inline uint64_t totalCharsFromMoon(const uint32_t moonOffset, const int moonPercentX100) {
  if (moonOffset == 0 || moonPercentX100 <= 0) return 0;
  return static_cast<uint64_t>(moonOffset) * 10000 / moonPercentX100;
}

inline uint32_t wholeBookWrittenOffset(const uint64_t totalChars, const int localPercentX100) {
  if (totalChars == 0 || localPercentX100 <= 0) return 0;
  if (localPercentX100 >= 10000) return static_cast<uint32_t>(totalChars);
  return static_cast<uint32_t>(totalChars * localPercentX100 / 10000);
}

// Total characters for a whole-book write/import, tolerant of a
// poisoned existing .po. The file's own offset/percent pair implies a
// total only when the offset really is a whole-book character count;
// the v3.15-poisoned pair (offset 698 at 49.99%) implies a 1,396-char
// book, and scaling the written offset from it would keep the offset
// three orders of magnitude too small even with chapter 0 restored.
// Sanity range against the local book's byte size: every character
// costs at least 1 byte and converted CJK HTML about 3, markup
// included rarely past 6, so a plausible total lies in
// [bookBytes/6, bookBytes]. Outside it, fall back to the caller's
// local estimate, then to bookBytes/3 (UTF-8 CJK) -- the percent is
// exact either way; only the offset's scale is estimated, and an
// approximately-right offset beats a poisoned one.
inline uint64_t wholeBookTotalChars(const Position& pos, const uint32_t bookBytes,
                                    const uint64_t estimatedTotalChars) {
  const uint64_t implied = totalCharsFromMoon(pos.offset, pos.percentX100);
  if (implied > 0 && (bookBytes == 0 || (implied >= bookBytes / 6 && implied <= bookBytes))) {
    return implied;
  }
  if (estimatedTotalChars > 0) return estimatedTotalChars;
  return bookBytes > 0 ? bookBytes / 3 : implied;
}

// Estimate the book's total visible characters from the local reading
// position: visibleOffset counts characters from the current spine's
// start to the reader's place, and the local percent locates that
// place inside the spine's percent range, so spine characters =
// visibleOffset / in-spine fraction, scaled to the whole book by byte
// size. Returns 0 when the inputs cannot support the estimate
// (no visible offset, place at/past the spine edges, result outside
// the plausible [bookBytes/6, bookBytes] range).
inline uint64_t estimateTotalCharsFromSpine(const uint32_t bookBytes, const uint32_t spineBytes,
                                            const int spineStartX100, const int spineEndX100,
                                            const int localPercentX100, const uint32_t visibleOffset) {
  if (bookBytes == 0 || spineBytes == 0 || visibleOffset == 0) return 0;
  const int spineSpan = spineEndX100 - spineStartX100;
  const int inSpine = localPercentX100 - spineStartX100;
  if (spineSpan <= 0 || inSpine <= 0 || inSpine > spineSpan) return 0;
  // total = visibleOffset * (spineSpan/inSpine) * (bookBytes/spineBytes)
  const uint64_t total = static_cast<uint64_t>(visibleOffset) * spineSpan * bookBytes /
                         (static_cast<uint64_t>(inSpine) * spineBytes);
  if (total < bookBytes / 6 || total > bookBytes) return 0;
  return total;
}

// WebDAV date to Unix seconds, 0 when unparseable. Accepts the RFC 9110
// IMF-fixdate ("Sun, 20 Dec 2026 10:15:30 GMT") and the ISO 8601 form
// some servers emit for getlastmodified ("2026-12-20T10:15:30Z" or with
// a numeric offset). This -- the WebDAV file's modification time -- is
// the Moon+ position's recency, never the stamp. Pure arithmetic
// (days-from-civil), no timezone state involved. A 0 result means
// "recency unknown"; the sync decision itself is position-based (see
// decideSync) and does not depend on it, so an unparseable date only
// loses log/merge recency, it cannot block either direction.
inline uint32_t parseHttpDate(const std::string& text) {
  unsigned long long day = 0, year = 0, hour = 0, minute = 0, second = 0;
  int month = 0;
  int64_t offsetSeconds = 0;
  if (text.size() >= 19 && text[4] == '-' && text[7] == '-' && (text[10] == 'T' || text[10] == ' ')) {
    const char* p = text.c_str();
    unsigned long long mon = 0;
    if (!detail::parseUint(p, year) || *p != '-') return 0;
    ++p;
    if (!detail::parseUint(p, mon) || *p != '-') return 0;
    ++p;
    if (!detail::parseUint(p, day) || (*p != 'T' && *p != ' ')) return 0;
    ++p;
    if (!detail::parseUint(p, hour) || *p != ':') return 0;
    ++p;
    if (!detail::parseUint(p, minute) || *p != ':') return 0;
    ++p;
    if (!detail::parseUint(p, second)) return 0;
    month = static_cast<int>(mon);
    if (*p == '+' || *p == '-') {
      const int sign = *p == '+' ? 1 : -1;
      ++p;
      unsigned long long oh = 0, om = 0;
      if (!detail::parseUint(p, oh)) return 0;
      if (*p == ':') ++p;
      if (!detail::parseUint(p, om)) return 0;
      offsetSeconds = sign * (static_cast<int64_t>(oh) * 3600 + static_cast<int64_t>(om) * 60);
    }
  } else {
    static const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const size_t comma = text.find(',');
    if (comma == std::string::npos) return 0;
    const char* p = text.c_str() + comma + 1;
    while (*p == ' ') ++p;
    if (!detail::parseUint(p, day) || *p != ' ') return 0;
    ++p;
    for (int i = 0; i < 12; ++i) {
      if (std::string(p, 3) == kMonths[i]) month = i + 1;
    }
    if (month == 0 || p[3] != ' ') return 0;
    p += 4;
    if (!detail::parseUint(p, year) || *p != ' ') return 0;
    ++p;
    if (!detail::parseUint(p, hour) || *p != ':') return 0;
    ++p;
    if (!detail::parseUint(p, minute) || *p != ':') return 0;
    ++p;
    if (!detail::parseUint(p, second)) return 0;
  }
  if (day < 1 || day > 31 || month < 1 || month > 12 || year < 1970 || year > 2100 || hour > 23 || minute > 59 ||
      second > 60) {
    return 0;
  }
  // Days from civil (Howard Hinnant's algorithm), epoch 1970-01-01.
  int64_t y = static_cast<int64_t>(year);
  const unsigned m = static_cast<unsigned>(month);
  const unsigned d = static_cast<unsigned>(day);
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const int64_t days = era * 146097 + static_cast<int64_t>(doe) - 719468;
  const int64_t unixSeconds = days * 86400 + static_cast<int64_t>(hour) * 3600 + static_cast<int64_t>(minute) * 60 +
                              static_cast<int64_t>(second) - offsetSeconds;
  return unixSeconds > 0 ? static_cast<uint32_t>(unixSeconds) : 0;
}

// Distance (percentX100 points) from a percent to a chapter's percent
// range [startX100, endX100]; 0 when inside. Used to validate that a
// chapter-numbering model actually fits Moon+'s own percent before SamOS
// writes a chapter number back.
inline int percentRangeDistance(const int percentX100, const int startX100, const int endX100) {
  if (percentX100 < startX100) return startX100 - percentX100;
  if (percentX100 > endX100) return percentX100 - endX100;
  return 0;
}

// Extract one XML element's text from a WebDAV PROPFIND response chunk,
// matching the local name regardless of namespace prefix (<d:href>,
// <href>, ...). Used to pair each .po href with its getlastmodified.
inline std::string xmlElementText(const std::string& chunk, const char* localName) {
  const std::string needle = std::string(localName) + ">";
  size_t pos = 0;
  while (true) {
    const size_t open = chunk.find(needle, pos);
    if (open == std::string::npos) return {};
    // The character before the local name must start the tag name or be a
    // namespace colon, so "href>" does not match inside "xhref>".
    if (open == 0 || chunk[open - 1] == '<' || chunk[open - 1] == ':') {
      const size_t start = open + needle.size();
      const size_t close = chunk.find('<', start);
      if (close == std::string::npos) return {};
      return chunk.substr(start, close - start);
    }
    pos = open + needle.size();
  }
}

// URL for one listed .po file, from the PROPFIND href exactly as the
// server spelled it. v3.11 reconstructed the URL from the decoded
// filename (folder + decoded name, re-encoded by the transport),
// which only encodes spaces and non-ASCII: a name containing '+',
// '%', '#', '?' or similar reserved characters re-encodes to a
// different resource than the href named. GET masked that (the
// transport follows redirects for GET, so a canonicalisation redirect
// still landed on the file and import worked); PUT does not follow
// redirects, so the same reconstruction could write nowhere -- or to
// a new file the phone never reads. The href is the server's own
// canonical spelling (%2B stays %2B), so both directions use it.
//   href absolute URL  -> as listed
//   href absolute path -> origin of baseUrl + href (the href already
//                         carries any base path prefix, e.g. /dav)
//   href relative      -> folderUrl + href
//   href empty         -> fallbackUrl (the reconstructed URL)
inline std::string davUrlForHref(const std::string& baseUrl, const std::string& href, const std::string& folderUrl,
                                 const std::string& fallbackUrl) {
  if (href.empty()) return fallbackUrl;
  if (href.rfind("http://", 0) == 0 || href.rfind("https://", 0) == 0) return href;
  if (href.front() == '/') {
    const size_t scheme = baseUrl.find("://");
    if (scheme == std::string::npos) return fallbackUrl;
    const size_t path = baseUrl.find('/', scheme + 3);
    const std::string origin = path == std::string::npos ? baseUrl : baseUrl.substr(0, path);
    return origin + href;
  }
  return folderUrl + href;
}

}  // namespace sam::moon_po
#endif  // SAMOS_PRODUCT
