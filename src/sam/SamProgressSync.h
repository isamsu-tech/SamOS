#pragma once
#ifdef SAMOS_PRODUCT
// SamOS cross-device reading-progress sync over WebDAV (manual, from
// Settings -> Network & Sync -> WebDAV progress sync).
//
// The server holds one small JSON file at <base>/samos/progress.json:
//   {"app":"SamOS","version":1,"updatedAt":<unix>,
//    "books":[{"title":"...","file":"book.epub","chapter":"...",
//              "percent":42.5,"spine":12,"spineCount":80,"page":3,
//              "totalPages":20,"updatedAt":<unix>}, ...]}
// Books match across devices by title (falling back to file name), so the
// same book in a different folder still syncs. Conflicts resolve to the
// newer updatedAt; applying a remote entry lands on the same chapter (and,
// when both devices paginate the same spine, the same page) -- page numbers
// may differ when font settings differ. Full format: docs/file-formats.md.
//
// Scope: the recent-books list (the books actually being read). Local
// timestamps come from a sidecar state file (/.crosspoint/
// samos-sync-state.json) plus progress.bin's modification time, because
// progress.bin itself carries no timestamp.
//
// The same sync also exchanges positions with Moon+ Reader (靜讀天下)
// through its .po cache sidecars for title/filename-matched books.
// That decision is position comparison, furthest wins (the
// CrossPoint/RickyOS KOReader smart-sync rule), with the two
// percent scales calibrated against each other at the last verified
// same place because Moon+'s layout percent can sit whole percent
// points away from the local byte-ratio estimate (see
// sam/SamMoonPo.h decideSyncCalibrated). For a book with a matched
// .po the json entry never overrides it. SamOS never creates a .po.
#include <cstdint>
#include <string>

namespace sam::progress_sync {

enum class Error : uint8_t {
  Ok,
  NotConfigured,  // server / username / password missing
  Network,        // transport failure or timeout
  Auth,           // 401/403 after Basic and Digest attempts
  Http,           // any other HTTP status (see httpCode)
  BadData,        // remote file is not a SamOS progress file
  LowMemory,      // heap too low to risk a TLS handshake
};

struct Result {
  Error error = Error::Ok;
  int httpCode = 0;
  uint16_t uploadedBooks = 0;  // entries in the merged file sent to the server
  uint16_t appliedBooks = 0;   // local books moved to the remote position (imports only)
  // Moon+ （靜讀天下） write-back, counted separately from the upload and
  // the local updates above: v3.13 folded verified writes into
  // appliedBooks, so "上傳 7 本" said nothing about whether the phone
  // file moved. moonStatus is the user-facing one-line summary (zh-TW,
  // SamOS ships zh-TW only): matched .po files, verified writes, and
  // the concrete skip/failure reason when nothing was written --
  // a guard skip must never again look like a successful write.
  uint16_t moonMatchedFiles = 0;   // .po files matched to a local book by name
  uint16_t moonWrittenBooks = 0;   // .po writes verified by read-back
  uint16_t moonImportedBooks = 0;  // local books moved to the phone position
  std::string moonStatus;
};

// --- exact whole-book TXT write-back arithmetic ------------------------------
// Pure helpers (no Arduino/HAL) so host tests exercise them directly
// (test/moon_po_sync). They live here, not SamMoonPo.h, because the
// exact-position scan that feeds them is SamProgressSync's own.
//
// Why: v3.17 wrote chapter 0 / 34.19% / offset 2359310 and the phone
// landed 1-2 chapters PAST the reader. The old whole-book write
// derived the offset from a percent: local byte-ratio percent
// (spine source bytes + page/totalPages fraction, collectLocal)
// plus the learned calibration drift, times a total character count
// implied by the existing .po's offset/percent. Every term biases
// the offset in the same direction when it errs: byte ratio is not
// char ratio (density varies across a book), the page fraction is
// pagination, not text, the percent is quantized to 0.01% (~690
// chars on a 6.9M-char book, a large share of a ~1000-char chapter),
// and adding drift to the percent before scaling inflates the
// offset itself even though Moon+ lands by offset. A +0.02..0.03%
// percent bias is 1-2 chapters at that scale.
//
// Exact route: scan the local TXT source once, counting characters
// under every plausible Moon+ counting convention at the same time,
// snapshot the counts at the current spine's source-range start and
// at the reader's visible offset inside the spine, and let a
// HEALTHY existing .po (its offset/percent pair implies a plausible
// total for this book) pick the convention whose scanned total
// matches the implied total. The written offset is then the exact
// character count to the reader's place under Moon+'s own
// convention, and the percent is derived from offset/total -- no
// byte ratio, no page fraction, no drift, no estimated scale. A
// poisoned .po (implausible implied total) or a scan whose totals
// match no convention (different edition / unknown convention)
// falls back to the previous percent-scaled write unchanged.
namespace exact_write {

enum Convention : uint8_t {
  Raw = 0,               // every codepoint, \r and \n both counted
  NormalizedNewline = 1, // CRLF counts once (line-reader normalization)
  Visible = 2,           // SamOS visible text: no \r/\n, no trailing spaces
  NoNewline = 3,         // no \r/\n, spaces all kept
  ConventionCount = 4,
};

struct Counts {
  uint64_t v[ConventionCount] = {};
};

// Streaming character counter over decoded codepoints. The caller
// decodes the source file (encoding from the chapter index) and
// feeds codepoints in order; non-ASCII codepoints may be fed as any
// value >= 0x100 except a leading BOM, which must be fed as 0xFEFF
// so it can be excluded from every convention. Visible counting
// mirrors TxtToHtml's visible accounting (lib/Txt/TxtToHtml.cpp):
// \r and \n are not visible, mid-line spaces are visible only when
// followed by more text on the line, line-start indent spaces are
// visible, and the spine's first character sits at visible offset 1
// (the generated body's opening newline), so the target passed to
// markSpineStart is visibleOffset-1 visible characters consumed.
class Counter {
 public:
  void feed(const uint32_t codepoint) {
    if (!fedAny_) {
      fedAny_ = true;
      if (codepoint == 0xFEFF) return;  // BOM: counted by no convention
    }
    uint32_t spineDelta = 0;
    if (spineActive_) spineDelta = applyVisible(spineVisibleState_, codepoint);
    if (spineActive_ && !positionFound_ && targetVisible_ > 0 && visibleInSpine_ < targetVisible_ &&
        visibleInSpine_ + spineDelta >= targetVisible_) {
      // Counts before this codepoint are the position counts; the
      // visible count is exact by construction (spine start + the
      // target), the other conventions may include a few pending
      // spaces already consumed when the target fell inside them.
      positionCounts_ = counts_;
      positionCounts_.v[Visible] = spineStartCounts_.v[Visible] + targetVisible_;
      positionFound_ = true;
    }
    counts_.v[Raw] += 1;
    counts_.v[NormalizedNewline] += (codepoint == '\n' && prevCr_) ? 0 : 1;
    counts_.v[NoNewline] += (codepoint == '\r' || codepoint == '\n') ? 0 : 1;
    counts_.v[Visible] += applyVisible(wholeVisibleState_, codepoint);
    if (spineActive_) visibleInSpine_ += spineDelta;
    prevCr_ = codepoint == '\r';
  }

  // Call when the scan reaches the current spine's source-range
  // start, before feeding its first character. targetVisible is the
  // visible characters consumed inside the spine at the reader's
  // place (visibleOffset-1); pass UINT32_MAX when only the spine
  // start/end counts are wanted (page-fraction interpolation).
  void markSpineStart(const uint32_t targetVisible) {
    spineActive_ = true;
    spineStartCounts_ = counts_;
    spineVisibleState_ = VisibleState{};
    visibleInSpine_ = 0;
    targetVisible_ = targetVisible;
    if (targetVisible == 0) {
      positionCounts_ = counts_;
      positionFound_ = true;
    }
  }

  // Call when the scan reaches the spine's source-range end, before
  // feeding the next spine's first character (or at EOF).
  void markSpineEnd() {
    spineEndCounts_ = counts_;
    if (spineActive_ && !positionFound_ && targetVisible_ != UINT32_MAX) {
      // Visible offset past the spine's visible text (stale
      // progress): clamp to the spine end rather than extrapolate.
      positionCounts_ = counts_;
      positionCounts_.v[Visible] = spineStartCounts_.v[Visible] + visibleInSpine_;
      positionFound_ = true;
    }
    spineActive_ = false;
  }

  const Counts& totalCounts() const { return counts_; }
  const Counts& spineStartCounts() const { return spineStartCounts_; }
  const Counts& spineEndCounts() const { return spineEndCounts_; }
  const Counts& positionCounts() const { return positionCounts_; }
  bool positionFound() const { return positionFound_; }
  uint32_t visibleInSpine() const { return visibleInSpine_; }

 private:
  struct VisibleState {
    bool atLineStart = true;
    uint32_t pendingSpaces = 0;
  };
  // Visible characters this codepoint adds, TxtToHtml rules.
  static uint32_t applyVisible(VisibleState& state, const uint32_t codepoint) {
    if (codepoint == '\r') {
      state.pendingSpaces = 0;
      return 0;
    }
    if (codepoint == '\n') {
      state.pendingSpaces = 0;
      state.atLineStart = true;
      return 0;
    }
    if (codepoint == ' ' && !state.atLineStart) {
      ++state.pendingSpaces;
      return 0;
    }
    const uint32_t delta = state.pendingSpaces + 1;
    state.pendingSpaces = 0;
    if (codepoint != ' ') state.atLineStart = false;
    return delta;
  }

  Counts counts_;
  Counts spineStartCounts_;
  Counts spineEndCounts_;
  Counts positionCounts_;
  VisibleState wholeVisibleState_;
  VisibleState spineVisibleState_;
  uint32_t visibleInSpine_ = 0;
  uint32_t targetVisible_ = UINT32_MAX;
  bool spineActive_ = false;
  bool positionFound_ = false;
  bool fedAny_ = false;
  bool prevCr_ = false;
};

// Position counts interpolated inside the spine by page fraction,
// for progress records without a visible offset. Chapter-local
// interpolation only: the spine start/end counts are exact, so the
// error is bounded by density variation inside one chapter.
inline Counts interpolateCounts(const Counts& spineStart, const Counts& spineEnd, const int page,
                                const int totalPages) {
  Counts out = spineStart;
  if (totalPages <= 0 || page <= 0) return out;
  const uint32_t clampedPage = static_cast<uint32_t>(page > totalPages ? totalPages : page);
  for (int i = 0; i < ConventionCount; ++i) {
    if (spineEnd.v[i] > spineStart.v[i]) {
      out.v[i] = spineStart.v[i] + (spineEnd.v[i] - spineStart.v[i]) * clampedPage / totalPages;
    }
  }
  return out;
}

// A .po pair is healthy calibration evidence only when its implied
// total is plausible for this book: every character costs at least
// 1 byte and converted CJK about 3, markup included rarely past 6,
// so the total lies in [bookBytes/6, bookBytes] (the same range
// moon_po::wholeBookTotalChars uses). The v3.15-poisoned pair
// (offset 698 at 49.99%, implying 1,396 chars) fails this and must
// not calibrate anything.
inline bool healthyImpliedTotal(const uint32_t moonOffset, const int moonPercentX100,
                                const uint32_t bookBytes, uint64_t& impliedTotal) {
  impliedTotal = 0;
  if (moonOffset == 0 || moonPercentX100 <= 0 || bookBytes == 0) return false;
  impliedTotal = static_cast<uint64_t>(moonOffset) * 10000 / moonPercentX100;
  return impliedTotal >= bookBytes / 6 && impliedTotal <= bookBytes;
}

struct ExactWrite {
  bool useExact = false;
  int convention = -1;
  uint32_t offset = 0;
  int percentX100 = 0;
  uint64_t totalChars = 0;
};

// Pick the counting convention a healthy .po calibrates and derive
// the written offset/percent from the exact counts. Moon+'s percent
// has two decimals, rounded or truncated, so the implied total is
// an interval (true percent within [written-0.005, written+0.01));
// the interval is widened by 0.1% of the implied total to absorb a
// percent that is not a pure offset/total quotient. Conventions
// differ by the book's newline/blank-line counts -- far more than
// that widening on any real book -- so a match identifies Moon+'s
// convention; no match means the scan and the .po describe
// different texts and the caller must fall back, not guess.
inline ExactWrite chooseExactWrite(const Counts& positionCounts, const Counts& totalCounts,
                                   const uint32_t moonOffset, const int moonPercentX100,
                                   const uint32_t bookBytes) {
  ExactWrite out;
  uint64_t implied = 0;
  if (!healthyImpliedTotal(moonOffset, moonPercentX100, bookBytes, implied)) return out;
  uint64_t low = static_cast<uint64_t>(moonOffset) * 10000 / (moonPercentX100 + 1);
  uint64_t high = moonPercentX100 > 0
                      ? static_cast<uint64_t>(moonOffset) * 20000 / (2 * moonPercentX100 - 1)
                      : UINT64_MAX;
  const uint64_t widen = implied / 1000;  // 0.1%
  low = low > widen ? low - widen : 0;
  high += widen;
  int best = -1;
  uint64_t bestDistance = UINT64_MAX;
  for (int i = 0; i < ConventionCount; ++i) {
    const uint64_t total = totalCounts.v[i];
    if (total == 0 || total < low || total > high) continue;
    if (positionCounts.v[i] > total) continue;
    const uint64_t distance = total > implied ? total - implied : implied - total;
    if (distance < bestDistance) {
      bestDistance = distance;
      best = i;
    }
  }
  if (best < 0) return out;
  const uint64_t total = totalCounts.v[best];
  const uint64_t offset = positionCounts.v[best];
  if (offset > UINT32_MAX) return out;
  out.useExact = true;
  out.convention = best;
  out.offset = static_cast<uint32_t>(offset);
  out.totalChars = total;
  const uint64_t percent = (offset * 10000 + total / 2) / total;
  out.percentX100 = percent > 10000 ? 10000 : static_cast<int>(percent);
  return out;
}

// Fallback when no source scan is possible (EPUB local copy, MD, or
// scan failure) but the .po is healthy and the reader's in-spine
// visible offset is known: anchor at the spine's exact byte
// boundary instead of the page-fraction percent. Characters before
// the spine still use the byte ratio through the healthy total --
// density error at the boundary remains -- but the in-spine term is
// the exact visible offset, and no drift or percent quantization
// enters the offset. Percent is derived from offset/total.
inline ExactWrite boundaryWrite(const uint64_t healthyTotalChars, const uint32_t spineStartBytes,
                                const uint32_t bookBytes, const uint32_t visibleOffset) {
  ExactWrite out;
  if (healthyTotalChars == 0 || bookBytes == 0 || spineStartBytes > bookBytes) return out;
  const uint64_t beforeSpine = healthyTotalChars * spineStartBytes / bookBytes;
  const uint64_t inSpine = visibleOffset > 0 ? visibleOffset - 1 : 0;
  const uint64_t offset = beforeSpine + inSpine;
  if (offset > healthyTotalChars || offset > UINT32_MAX) return out;
  out.useExact = true;
  out.convention = -1;  // boundary-anchored, not a scanned convention
  out.offset = static_cast<uint32_t>(offset);
  out.totalChars = healthyTotalChars;
  const uint64_t percent = (offset * 10000 + healthyTotalChars / 2) / healthyTotalChars;
  out.percentX100 = percent > 10000 ? 10000 : static_cast<int>(percent);
  return out;
}

// Behind-guard for the exact write: the percent guard alone can
// reject a genuinely-ahead reader when the exact percent sits a
// rounding step behind Moon+'s written percent. With a healthy
// .po the offsets are in the same convention, so an offset ahead
// of Moon+'s is direct evidence the write moves the phone forward.
inline bool writtenAcceptable(const int writtenPercentX100, const int moonPercentX100,
                              const uint32_t writtenOffset, const uint32_t moonOffset,
                              const bool moonPairHealthy) {
  if (writtenPercentX100 >= moonPercentX100 - 2) return true;
  return moonPairHealthy && writtenOffset > moonOffset;
}

}  // namespace exact_write

// One full sync: GET the remote file (404 = first sync), merge with local
// progress (newer wins), apply remote winners locally, PUT the merged file
// back (creating the samos/ folder when needed). Blocking network + SD work;
// call it the way KOReaderAuthActivity calls its client, with a "syncing"
// screen already requested. Never throws and always returns -- failures are
// reported in Result, nothing here can wedge the UI.
Result syncNow();

// Unix time of the last successful sync, 0 when never (settings page row).
uint32_t lastSyncAt();

}  // namespace sam::progress_sync
#endif  // SAMOS_PRODUCT
