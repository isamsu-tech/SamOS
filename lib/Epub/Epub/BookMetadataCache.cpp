#include "BookMetadataCache.h"

#include <BufferedFile.h>
#include <Logging.h>
#include <Memory.h>
#include <Serialization.h>
#include <Utf8.h>
#include <ZipFile.h>

#include <cstdlib>
#include <deque>
#include <optional>
#include <string_view>

#include "FsHelpers.h"
#include "TocHref.h"

namespace {
// v9: TOC/book titles stored NFC-composed (upstream NFC normalization). The byte
// layout is identical to the fork's v8 and upstream's v8 (both added the `language`
// field), but those two v8 lineages stored titles un-normalized; the `!=` version
// check cannot tell "same number, NFC vs non-NFC" apart, so bump to 9 to force a
// one-time clean re-parse that re-composes existing caches' titles to NFC.
// v11: ignore ambiguous guide text references. Upstream shipped that behavior
// as v10, so CrossMux advances past both lineages to avoid a version collision.
// v12 (SamOS): header A gains the source identity (uint64 size + uint32 FAT
// mtime) after the counts, so a book replaced at the same path invalidates
// its spine/TOC cache instead of serving the previous edition. One-time
// re-parse per book on upgrade; sections/CSS/cover caches are kept unless
// the identity actually mismatches.
// v13 (SamOS v2.6): byte layout unchanged; TOC href -> spine resolution is
// now tolerant ("." path components dropped, NCX hrefs resolved against the
// NCX's own folder, case/file-name fallback when unique, nav with no usable
// entry falls back to NCX). Books cached by the exact-match resolver can
// carry spineIndex == -1 on every chapter -- a contents list that renders
// but cannot jump -- so force one re-parse to rebuild their TOC mapping.
constexpr uint8_t BOOK_CACHE_VERSION = 13;
constexpr char bookBinFile[] = "/book.bin";
constexpr char tmpSpineBinFile[] = "/spine.bin.tmp";
constexpr char tmpTocBinFile[] = "/toc.bin.tmp";
// Buffer size for the buildBookBin streams. 3 buffers x 4KB, transient (freed on
// return); 4KB = 8 SD sectors per transfer, enough to stop the sector-cache thrash.
constexpr size_t BUILD_IO_BUFFER_SIZE = 4096;

// Entry (de)serializers, templated so they run over HalFile and the Buffered*
// wrappers alike (two instantiations each -- a few hundred bytes of flash, in
// exchange for the build path streaming at SD speed instead of per-pod).
template <typename F>
uint32_t writeSpineEntryTo(F& file, const BookMetadataCache::SpineEntry& entry) {
  const uint32_t pos = file.position();
  serialization::writeString(file, entry.href);
  serialization::writePod(file, entry.cumulativeSize);
  serialization::writePod(file, entry.tocIndex);
  return pos;
}

template <typename F>
uint32_t writeTocEntryTo(F& file, const BookMetadataCache::TocEntry& entry) {
  const uint32_t pos = file.position();
  serialization::writeString(file, entry.title);
  serialization::writeString(file, entry.href);
  serialization::writeString(file, entry.anchor);
  serialization::writePod(file, entry.level);
  serialization::writePod(file, entry.spineIndex);
  return pos;
}

template <typename F>
bool readSpineEntryFrom(F& file, BookMetadataCache::SpineEntry& entry) {
  BookMetadataCache::SpineEntry next;
  if (!serialization::readString(file, next.href, serialization::MAX_PATH_BYTES) ||
      !serialization::readPod(file, next.cumulativeSize) || !serialization::readPod(file, next.tocIndex)) {
    return false;
  }
  entry = std::move(next);
  return true;
}

bool readSpineCumulativeSize(HalFile& file, uint32_t& cumulativeSize) {
  uint32_t hrefLength = 0;
  if (!serialization::readPod(file, hrefLength)) return false;
  const size_t position = file.position();
  const size_t fileSize = file.size();
  constexpr size_t trailingBytes = sizeof(uint32_t) + sizeof(int16_t);
  if (position > fileSize || hrefLength > fileSize - position || trailingBytes > fileSize - position - hrefLength ||
      !file.seek(position + hrefLength)) {
    return false;
  }
  int16_t tocIndex = -1;
  return serialization::readPod(file, cumulativeSize) && serialization::readPod(file, tocIndex);
}

template <typename F>
bool readTocEntryFrom(F& file, BookMetadataCache::TocEntry& entry) {
  BookMetadataCache::TocEntry next;
  if (!serialization::readString(file, next.title, serialization::MAX_TEXT_BYTES) ||
      !serialization::readString(file, next.href, serialization::MAX_PATH_BYTES) ||
      !serialization::readString(file, next.anchor, serialization::MAX_PATH_BYTES) ||
      !serialization::readPod(file, next.level) || !serialization::readPod(file, next.spineIndex)) {
    return false;
  }
  entry = std::move(next);
  return true;
}
// Chapter titles arrive from NCX/nav labels (often pretty-printed with a
// newline + indent inside <text>/<a>), TXT chapter lines, and old caches
// written before any cleaning existed. A trailing control/invalid sequence
// renders as the missing-glyph diamond-question mark at the end of every
// chapter row, so titles are cleaned at both ends of the cache: on write
// (createTocEntry, so new book.bin/chapters-derived TOCs store clean text)
// and on read (getTocEntry, so an existing book.bin -- including one built
// from an old chapters.bin -- displays clean without a cache-version bump
// forcing a re-parse of every book). One transient same-size string; the
// title itself is already a heap string from the cache read.
bool isTitleSpace(const uint32_t cp) {
  return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\f' || cp == '\v' || cp == 0x85 ||
         cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 ||
         cp == 0x202F || cp == 0x205F || cp == 0x3000;
}

bool isTitleInvisible(const uint32_t cp) {
  return cp < 0x20 || (cp >= 0x7F && cp <= 0x9F) || cp == 0xAD || (cp >= 0x200B && cp <= 0x200F) ||
         (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2060 && cp <= 0x2064) || cp == 0xFEFF ||
         (cp >= 0xFFF9 && cp <= 0xFFFB) || (cp >= 0xFFFC && cp <= 0xFFFF);
}

// Expat already decodes entities in NCX/nav labels, but a TXT/Markdown title
// (or a label that was entity-escaped twice) can still carry literal
// "&nbsp;"/"&#160;" text; decode the common named and numeric forms so a
// trailing one becomes whitespace/a replacement char the cleaner then drops
// instead of showing literally. Unknown entities are left as-is.
std::string decodeTitleEntities(const std::string& title) {
  if (title.find('&') == std::string::npos) return title;
  static constexpr struct {
    const char* name;
    uint32_t cp;
  } kNamed[] = {{"nbsp", 0xA0}, {"amp", '&'},   {"lt", '<'},      {"gt", '>'},     {"quot", '"'},
                {"apos", '\''}, {"hellip", 0x2026}, {"mdash", 0x2014}, {"ndash", 0x2013}, {"middot", 0xB7},
                {"laquo", 0xAB}, {"raquo", 0xBB}, {"copy", 0xA9},  {"reg", 0xAE},   {"trade", 0x2122}};
  std::string out;
  out.reserve(title.size());
  size_t i = 0;
  while (i < title.size()) {
    if (title[i] != '&') {
      out += title[i++];
      continue;
    }
    const size_t semi = title.find(';', i + 1);
    if (semi == std::string::npos || semi - i > 10 || semi == i + 1) {
      out += title[i++];
      continue;
    }
    const std::string_view body(title.data() + i + 1, semi - i - 1);
    uint32_t cp = 0;
    bool decoded = false;
    if (body[0] == '#') {
      const bool hex = body.size() > 1 && (body[1] == 'x' || body[1] == 'X');
      uint32_t value = 0;
      bool any = false;
      bool valid = true;
      for (size_t j = hex ? 2 : 1; j < body.size(); ++j) {
        const char c = body[j];
        const int digit = c >= '0' && c <= '9'   ? c - '0'
                          : hex && c >= 'a' && c <= 'f' ? c - 'a' + 10
                          : hex && c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                        : -1;
        if (digit < 0) {
          valid = false;
          break;
        }
        any = true;
        value = value * (hex ? 16 : 10) + static_cast<uint32_t>(digit);
        if (value > 0x10FFFF) value = 0x110000;  // clamp; becomes U+FFFD below
      }
      if (valid && any) {
        cp = value == 0 || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF) ? REPLACEMENT_GLYPH : value;
        decoded = true;
      }
    } else {
      for (const auto& named : kNamed) {
        if (body == named.name) {
          cp = named.cp;
          decoded = true;
          break;
        }
      }
    }
    if (!decoded) {
      out += title[i++];
      continue;
    }
    utf8AppendCodepoint(cp, out);
    i = semi + 1;
  }
  return out;
}

std::string cleanChapterTitle(const std::string& title) {
  const std::string decoded = decodeTitleEntities(title);
  std::string out;
  out.reserve(decoded.size());
  const unsigned char* p = reinterpret_cast<const unsigned char*>(decoded.c_str());
  bool pendingSpace = false;
  while (const uint32_t cp = utf8NextCodepoint(&p)) {
    if (isTitleSpace(cp)) {
      pendingSpace = !out.empty();
      continue;
    }
    if (isTitleInvisible(cp)) continue;
    if (pendingSpace) {
      out += ' ';
      pendingSpace = false;
    }
    // Invalid UTF-8 decodes to U+FFFD here; an internal one stays visible
    // (honest about undecodable text), a trailing one is stripped below.
    utf8AppendCodepoint(cp, out);
  }
  // Strip trailing replacement chars (and any space before them): they come
  // from a truncated/invalid tail sequence -- e.g. half of a UTF-16 line
  // ending left in a TXT chapter title -- never from real title text.
  constexpr std::string_view kReplacement = "\xEF\xBF\xBD";
  while (!out.empty()) {
    if (out.back() == ' ') {
      out.pop_back();
    } else if (out.size() >= kReplacement.size() &&
               out.compare(out.size() - kReplacement.size(), kReplacement.size(), kReplacement) == 0) {
      out.resize(out.size() - kReplacement.size());
    } else {
      break;
    }
  }
  return out;
}

// Size+mtime of the source book; false when it cannot be opened (missing
// card/file), in which case callers must not treat the cache as stale.
bool statSource(const std::string& path, uint64_t& size, uint32_t& mtime) {
  HalFile file;
  if (!Storage.openFileForRead("BMC", path, file)) return false;
  size = file.fileSize64();
  mtime = file.modificationTime();
  file.close();
  return true;
}
}  // namespace

/* ============= WRITING / BUILDING FUNCTIONS ================ */

bool BookMetadataCache::beginWrite() {
  buildMode = true;
  buildIoFailed = false;
  spineCount = 0;
  tocCount = 0;
  validTocCount = 0;
  LOG_DBG("BMC", "Entering write mode");
  return true;
}

bool BookMetadataCache::beginContentOpfPass() {
  LOG_DBG("BMC", "Beginning content opf pass");

  // Open spine file for writing
  if (!Storage.openFileForWrite("BMC", cachePath + tmpSpineBinFile, spineFile)) {
    return false;
  }
  // Wrapper OOM is fine: createSpineEntry falls back to unbuffered writes.
  passOut = makeUniqueNoThrow<serialization::BufferedFileWriter>(spineFile, BUILD_IO_BUFFER_SIZE);
  return true;
}

bool BookMetadataCache::endContentOpfPass() {
  const bool flushed = !passOut || passOut->flush();
  passOut.reset();
  // Explicit close() required: member variable persists beyond function scope
  spineFile.close();
  if (!flushed) {
    LOG_ERR("BMC", "Failed writing spine tmp file");
  }
  return flushed;
}

bool BookMetadataCache::beginTocPass() {
  LOG_DBG("BMC", "Beginning toc pass");

  if (!Storage.openFileForRead("BMC", cachePath + tmpSpineBinFile, spineFile)) {
    return false;
  }
  if (!Storage.openFileForWrite("BMC", cachePath + tmpTocBinFile, tocFile)) {
    // Explicit close() required: member variable persists beyond function scope
    spineFile.close();
    return false;
  }

  spineHrefFallbackIndex.clear();
  if (spineCount >= LARGE_SPINE_THRESHOLD) {
    spineHrefIndex.clear();
    spineHrefIndex.resize(spineCount);
    // Tolerant-match fallback index (TocHref.h): 24 B/spine on top of the
    // exact index. Only when the heap clearly affords it -- a starved device
    // keeps the exact index and pays a sequential spine scan per exact miss
    // instead of risking an allocation failure mid-indexing.
    const bool buildFallback = ESP.getMaxAllocHeap() > static_cast<size_t>(spineCount) * 96;
    if (buildFallback) spineHrefFallbackIndex.resize(spineCount);
    spineFile.seek(0);
    for (int i = 0; i < spineCount; i++) {
      SpineEntry entry;
      if (!readSpineEntry(spineFile, entry)) {
        LOG_ERR("BMC", "Spine tmp file is truncated at entry %d", i);
        spineFile.close();
        tocFile.close();
        return false;
      }
      // Hash the normalised href: createTocEntry normalises the TOC href the
      // same way, so a spine href still carrying a "." component (or a TOC
      // href that had one) hashes identically on both sides.
      const std::string href = FsHelpers::normalisePath(entry.href);
      SpineHrefIndexEntry idx;
      idx.hrefHash = fnvHash64(href);
      idx.hrefLen = static_cast<uint16_t>(href.size());
      idx.spineIndex = static_cast<int16_t>(i);
      spineHrefIndex[i] = idx;
      if (buildFallback) {
        const std::string_view base = toc_href::basename(href);
        SpineHrefFallbackEntry fb;
        fb.hrefHashCI = toc_href::hashCaseInsensitive(href);
        fb.basenameHashCI = toc_href::hashCaseInsensitive(base);
        fb.hrefLen = static_cast<uint16_t>(href.size());
        fb.basenameLen = static_cast<uint16_t>(base.size());
        fb.spineIndex = static_cast<int16_t>(i);
        spineHrefFallbackIndex[i] = fb;
      }
    }
    std::sort(spineHrefIndex.begin(), spineHrefIndex.end(),
              [](const SpineHrefIndexEntry& a, const SpineHrefIndexEntry& b) {
                return a.hrefHash < b.hrefHash || (a.hrefHash == b.hrefHash && a.hrefLen < b.hrefLen);
              });
    if (buildFallback) {
      std::sort(spineHrefFallbackIndex.begin(), spineHrefFallbackIndex.end(),
                [](const SpineHrefFallbackEntry& a, const SpineHrefFallbackEntry& b) {
                  return a.hrefHashCI < b.hrefHashCI || (a.hrefHashCI == b.hrefHashCI && a.hrefLen < b.hrefLen);
                });
    }
    spineFile.seek(0);
    useSpineHrefIndex = true;
    LOG_DBG("BMC", "Using fast index for %d spine items (fallback %s)", spineCount, buildFallback ? "on" : "off");
  } else {
    useSpineHrefIndex = false;
  }

  // Wrapper OOM is fine: createTocEntry falls back to unbuffered writes.
  passOut = makeUniqueNoThrow<serialization::BufferedFileWriter>(tocFile, BUILD_IO_BUFFER_SIZE);
  return true;
}

bool BookMetadataCache::endTocPass() {
  const bool flushed = !passOut || passOut->flush();
  passOut.reset();
  if (!flushed || buildIoFailed) {
    LOG_ERR("BMC", "Failed writing toc tmp file");
  }
  // Explicit close() required: member variables persist beyond function scope
  tocFile.close();
  spineFile.close();

  spineHrefIndex.clear();
  spineHrefIndex.shrink_to_fit();
  spineHrefFallbackIndex.clear();
  spineHrefFallbackIndex.shrink_to_fit();
  useSpineHrefIndex = false;

  return flushed && !buildIoFailed;
}

bool BookMetadataCache::endWrite() {
  if (!buildMode) {
    LOG_DBG("BMC", "endWrite called but not in build mode");
    return false;
  }

  buildMode = false;
  LOG_DBG("BMC", "Wrote %d spine, %d TOC entries", spineCount, tocCount);
  return true;
}

bool BookMetadataCache::buildBookBin(const std::string& epubPath, const BookMetadata& metadata, ZipFile* sharedZip) {
  // Open all three files, writing to meta, reading from spine and toc
  if (!Storage.openFileForWrite("BMC", cachePath + bookBinFile, bookFile)) {
    return false;
  }

  if (!Storage.openFileForRead("BMC", cachePath + tmpSpineBinFile, spineFile)) {
    // Explicit close() required: member variable persists beyond function scope
    bookFile.close();
    return false;
  }

  if (!Storage.openFileForRead("BMC", cachePath + tmpTocBinFile, tocFile)) {
    // Explicit close() required: member variables persist beyond function scope
    bookFile.close();
    spineFile.close();
    return false;
  }

  // Buffered streams for the whole build: every access below is sequential per
  // file, but interleaved ACROSS files, which thrashes SdFat's single shared
  // sector cache when unbuffered (one 512B SD transaction per 4-byte pod --
  // measured 31s for a 1,732-spine omnibus). Three 4KB buffers, freed on return.
  serialization::BufferedFileWriter bookOut(bookFile, BUILD_IO_BUFFER_SIZE);
  serialization::BufferedFileReader spineIn(spineFile, BUILD_IO_BUFFER_SIZE);
  serialization::BufferedFileReader tocIn(tocFile, BUILD_IO_BUFFER_SIZE);
  const auto failBuild = [&](const char* message) {
    LOG_ERR("BMC", "%s", message);
    bookOut.flush();
    bookFile.close();
    spineFile.close();
    tocFile.close();
    Storage.remove((cachePath + bookBinFile).c_str());
    return false;
  };

  uint64_t sourceSize = 0;
  uint32_t sourceMtime = 0;
  statSource(epubPath, sourceSize, sourceMtime);  // zeros = unknown, size-only/no check on load
  constexpr uint32_t headerASize = sizeof(BOOK_CACHE_VERSION) + /* LUT Offset */ sizeof(uint32_t) +
                                   sizeof(spineCount) + sizeof(tocCount) + sizeof(uint64_t) + sizeof(uint32_t);
  const uint32_t metadataSize = metadata.title.size() + metadata.author.size() + metadata.language.size() +
                                metadata.coverItemHref.size() + metadata.textReferenceHref.size() +
                                sizeof(uint32_t) * 5;
  const uint32_t lutSize = sizeof(uint32_t) * spineCount + sizeof(uint32_t) * tocCount;
  const uint32_t lutOffset = headerASize + metadataSize;

  // Header A
  serialization::writePod(bookOut, BOOK_CACHE_VERSION);
  serialization::writePod(bookOut, lutOffset);
  serialization::writePod(bookOut, spineCount);
  serialization::writePod(bookOut, tocCount);
  serialization::writePod(bookOut, sourceSize);
  serialization::writePod(bookOut, sourceMtime);
  // Metadata
  serialization::writeString(bookOut, metadata.title);
  serialization::writeString(bookOut, metadata.author);
  serialization::writeString(bookOut, metadata.language);
  serialization::writeString(bookOut, metadata.coverItemHref);
  serialization::writeString(bookOut, metadata.textReferenceHref);

  // Loop through spine entries, writing LUT positions
  spineIn.seek(0);
  for (int i = 0; i < spineCount; i++) {
    const uint32_t pos = spineIn.position();
    SpineEntry entry;
    if (!readSpineEntryFrom(spineIn, entry)) return failBuild("Spine tmp file is truncated while building LUT");
    serialization::writePod(bookOut, pos + lutOffset + lutSize);
  }
  // Total size of the spine tmp file: entries land in book.bin after the toc LUT
  // and the full spine block, so toc LUT positions are offset by it.
  const auto spineBytes = static_cast<uint32_t>(spineIn.position());

  // Loop through toc entries, writing LUT positions
  tocIn.seek(0);
  for (int i = 0; i < tocCount; i++) {
    const uint32_t pos = tocIn.position();
    TocEntry entry;
    if (!readTocEntryFrom(tocIn, entry)) return failBuild("TOC tmp file is truncated while building LUT");
    serialization::writePod(bookOut, pos + lutOffset + lutSize + spineBytes);
  }

  // LUTs complete
  // Loop through spines from spine file matching up TOC indexes, calculating cumulative size and writing to book.bin

  // Build spineIndex->tocIndex mapping in one pass (O(n) instead of O(n*m))
  std::deque<int16_t> spineToTocIndex(spineCount, -1);
  tocIn.seek(0);
  for (int j = 0; j < tocCount; j++) {
    TocEntry tocEntry;
    if (!readTocEntryFrom(tocIn, tocEntry)) return failBuild("TOC tmp file is truncated while mapping entries");
    if (tocEntry.spineIndex >= 0 && tocEntry.spineIndex < spineCount) {
      if (spineToTocIndex[tocEntry.spineIndex] == -1) {
        spineToTocIndex[tocEntry.spineIndex] = static_cast<int16_t>(j);
      }
    }
  }

  const bool isZip = !FsHelpers::hasTxtExtension(epubPath) && !FsHelpers::hasMarkdownExtension(epubPath);
  // Reuse the caller's open archive when offered (first-open build): its
  // EOCD scan and central-dir cursor are already paid for.
  ZipFile ownZip(epubPath);
  ZipFile& zip = sharedZip ? *sharedZip : ownZip;
  std::optional<std::deque<uint32_t>> spineSizes;
  size_t rawSize = 0;
  if (isZip) {
    // Pre-open zip file to speed up size calculations
    if (!zip.isOpen() && !zip.open()) {
      LOG_ERR("BMC", "Could not open EPUB zip for size calculations");
      // Explicit close() required: member variables persist beyond function scope
      bookFile.close();
      spineFile.close();
      tocFile.close();
      return false;
    }
    // NOTE: We intentionally skip calling loadAllFileStatSlims() here.
    // For large EPUBs (2000+ chapters), pre-loading all ZIP central directory entries
    // into memory causes OOM crashes on ESP32-C3's limited ~380KB RAM.
    // Instead, for large books we use a one-pass batch lookup that scans the ZIP
    // central directory once and matches against spine targets using hash comparison.
    // This is O(n*log(m)) instead of O(n*m) while avoiding memory exhaustion.
    // See: https://github.com/crosspoint-reader/crosspoint-reader/issues/134

    // Batch lookup is one central-dir scan total; per-spine lookups are
    // only cheap while spine order matches central-dir order (cursor),
    // and degrade to spineCount full scans when it does not. The targets
    // deque is ~16 B/spine transient; the heap guard keeps a starved
    // device on the per-spine path instead of a throwing allocation.
    constexpr int kBatchSizeLookupThreshold = 32;
    if (spineCount >= kBatchSizeLookupThreshold &&
        ESP.getMaxAllocHeap() > static_cast<size_t>(spineCount) * 64) {
      LOG_DBG("BMC", "Using batch size lookup for %d spine items", spineCount);

      std::deque<ZipFile::SizeTarget> targets;
      targets.resize(spineCount);

      spineIn.seek(0);
      for (int i = 0; i < spineCount; i++) {
        SpineEntry entry;
        if (!readSpineEntryFrom(spineIn, entry)) return failBuild("Spine tmp file truncated during ZIP size lookup");
        std::string path = FsHelpers::normalisePath(entry.href);

        ZipFile::SizeTarget t;
        t.hash = ZipFile::fnvHash64(path.c_str(), path.size());
        t.len = static_cast<uint16_t>(path.size());
        t.index = static_cast<uint16_t>(i);
        targets[i] = t;
      }

      std::sort(targets.begin(), targets.end(), [](const ZipFile::SizeTarget& a, const ZipFile::SizeTarget& b) {
        return a.hash < b.hash || (a.hash == b.hash && a.len < b.len);
      });

      spineSizes.emplace(spineCount, 0);
      int matched = zip.fillUncompressedSizes(targets, *spineSizes);
      LOG_DBG("BMC", "Batch lookup matched %d/%d spine items", matched, spineCount);
    }
  } else {
    HalFile rawFile;
    if (Storage.openFileForRead("BMC", epubPath, rawFile)) {
      rawSize = rawFile.size();
    }
  }

  uint32_t cumSize = 0;
  spineIn.seek(0);
  int lastSpineTocIndex = -1;
  for (int i = 0; i < spineCount; i++) {
    SpineEntry spineEntry;
    if (!readSpineEntryFrom(spineIn, spineEntry)) {
      return failBuild("Spine tmp file is truncated while finalizing entries");
    }

    spineEntry.tocIndex = spineToTocIndex[i];
    if (spineEntry.tocIndex == -1) {
      if (isZip) {
        LOG_DBG("BMC", "Warning: Could not find TOC entry for spine item %d: %s, using title from last section", i,
                spineEntry.href.c_str());
      }
      spineEntry.tocIndex = lastSpineTocIndex;
    }
    lastSpineTocIndex = spineEntry.tocIndex;

    size_t itemSize = rawSize;
    if (!isZip) {
      // Chapter-spine TXT hrefs encode their source range
      // ("txt/<start>-<end>.html"); the cumulative size must be the range
      // length so book percent / percent jumps map onto chapters by table
      // lookup. Single-spine TXT/MD ("content.html") keeps the file size.
      const std::string& href = spineEntry.href;
      if (href.size() > 12 && href.compare(0, 4, "txt/") == 0 &&
          href.compare(href.size() - 5, 5, ".html") == 0) {
        const size_t dash = href.find('-', 4);
        if (dash != std::string::npos && dash > 4 && dash + 1 < href.size() - 5) {
          const uint32_t rangeStart = static_cast<uint32_t>(std::strtoul(href.c_str() + 4, nullptr, 10));
          const uint32_t rangeEnd = static_cast<uint32_t>(std::strtoul(href.c_str() + dash + 1, nullptr, 10));
          if (rangeEnd > rangeStart) itemSize = rangeEnd - rangeStart;
        }
      }
    }
    if (isZip) {
      itemSize = spineSizes ? (*spineSizes)[i] : 0;
      if (itemSize == 0) {
        const std::string path = FsHelpers::normalisePath(spineEntry.href);
        if (!zip.getInflatedFileSize(path.c_str(), &itemSize)) {
          LOG_ERR("BMC", "Warning: Could not get size for spine item: %s", path.c_str());
        }
      }
    }

    cumSize += itemSize;
    spineEntry.cumulativeSize = cumSize;
    writeSpineEntryTo(bookOut, spineEntry);
  }
  spineSizes.reset();
  if (isZip && !sharedZip) zip.close();

  // Loop through toc entries from toc file writing to book.bin
  tocIn.seek(0);
  for (int i = 0; i < tocCount; i++) {
    TocEntry tocEntry;
    if (!readTocEntryFrom(tocIn, tocEntry)) return failBuild("TOC tmp file is truncated while finalizing entries");
    writeTocEntryTo(bookOut, tocEntry);
  }

  const bool written = bookOut.flush();

  // Explicit close() required: member variables persist beyond function scope
  bookFile.close();
  spineFile.close();
  tocFile.close();

  if (!written) {
    // A short write (card full/removed) would leave a truncated book.bin that
    // still passes the version check on load; remove it so the next open rebuilds.
    LOG_ERR("BMC", "Failed writing book.bin, removing truncated file");
    Storage.remove((cachePath + bookBinFile).c_str());
    return false;
  }

  LOG_DBG("BMC", "Successfully built book.bin");
  return true;
}

bool BookMetadataCache::cleanupTmpFiles() const {
  const auto spineBinFile = cachePath + tmpSpineBinFile;
  if (Storage.exists(spineBinFile.c_str())) {
    Storage.remove(spineBinFile.c_str());
  }
  const auto tocBinFile = cachePath + tmpTocBinFile;
  if (Storage.exists(tocBinFile.c_str())) {
    Storage.remove(tocBinFile.c_str());
  }
  return true;
}

uint32_t BookMetadataCache::writeSpineEntry(HalFile& file, const SpineEntry& entry) const {
  return writeSpineEntryTo(file, entry);
}

uint32_t BookMetadataCache::writeTocEntry(HalFile& file, const TocEntry& entry) const {
  return writeTocEntryTo(file, entry);
}

// Note: for the LUT to be accurate, this **MUST** be called for all spine items before `addTocEntry` is ever called
// this is because in this function we're marking positions of the items
void BookMetadataCache::createSpineEntry(const std::string& href) {
  if (!buildMode || !spineFile) {
    LOG_DBG("BMC", "createSpineEntry called but not in build mode");
    return;
  }

  const SpineEntry entry(href, 0, -1);
  if (passOut) {
    writeSpineEntryTo(*passOut, entry);
  } else {
    writeSpineEntry(spineFile, entry);
  }
  spineCount++;
}

void BookMetadataCache::createTocEntry(const std::string& title, const std::string& href, const std::string& anchor,
                                       const uint8_t level) {
  if (!buildMode || !tocFile || !spineFile) {
    LOG_DBG("BMC", "createTocEntry called but not in build mode");
    return;
  }

  // Normalise once here so every producer (nav, NCX, TXT) is matched and
  // stored the same way: a "." component or a redundant folder prefix in a
  // TOC href must not miss the spine href it points at (TocHref.h).
  const std::string target = FsHelpers::normalisePath(href);
  int16_t spineIndex = -1;

  if (useSpineHrefIndex) {
    const uint64_t targetHash = fnvHash64(target);
    const uint16_t targetLen = static_cast<uint16_t>(target.size());
    const auto it =
        std::lower_bound(spineHrefIndex.begin(), spineHrefIndex.end(), SpineHrefIndexEntry{targetHash, targetLen, 0},
                         [](const SpineHrefIndexEntry& a, const SpineHrefIndexEntry& b) {
                           return a.hrefHash < b.hrefHash || (a.hrefHash == b.hrefHash && a.hrefLen < b.hrefLen);
                         });
    if (it != spineHrefIndex.end() && it->hrefHash == targetHash && it->hrefLen == targetLen) {
      spineIndex = it->spineIndex;
    }

    if (spineIndex == -1 && !spineHrefFallbackIndex.empty()) {
      // Case-insensitive full path, unique hits only (hash+length duplicates
      // are treated as ambiguous, never guessed).
      const uint64_t hashCI = toc_href::hashCaseInsensitive(target);
      auto fb = std::lower_bound(spineHrefFallbackIndex.begin(), spineHrefFallbackIndex.end(), hashCI,
                                 [](const SpineHrefFallbackEntry& e, const uint64_t value) {
                                   return e.hrefHashCI < value;
                                 });
      int matches = 0;
      int16_t match = -1;
      for (; fb != spineHrefFallbackIndex.end() && fb->hrefHashCI == hashCI; ++fb) {
        if (fb->hrefLen != targetLen) continue;
        ++matches;
        match = fb->spineIndex;
      }
      if (matches == 1) spineIndex = match;

      if (spineIndex == -1) {
        // File-name fallback: linear over the RAM index (no SD reads),
        // again unique hits only.
        const std::string_view base = toc_href::basename(target);
        if (!base.empty()) {
          const uint64_t baseHashCI = toc_href::hashCaseInsensitive(base);
          matches = 0;
          match = -1;
          for (const auto& e : spineHrefFallbackIndex) {
            if (e.basenameHashCI == baseHashCI && e.basenameLen == base.size()) {
              ++matches;
              match = e.spineIndex;
              if (matches > 1) break;
            }
          }
          if (matches == 1) spineIndex = match;
        }
      }
    }
  }

  if (spineIndex == -1 && !useSpineHrefIndex) {
    // Small book: one sequential scan with the tolerant matcher (exact,
    // then unique case-insensitive path, then unique file name).
    toc_href::HrefMatcher matcher(target);
    spineFile.seek(0);
    for (int i = 0; i < spineCount; i++) {
      SpineEntry spineEntry;
      if (!readSpineEntry(spineFile, spineEntry)) {
        LOG_ERR("BMC", "Spine tmp file is truncated while resolving TOC href");
        buildIoFailed = true;
        return;
      }
      matcher.consider(i, FsHelpers::normalisePath(spineEntry.href));
    }
    spineIndex = static_cast<int16_t>(matcher.result());
  } else if (spineIndex == -1 && spineHrefFallbackIndex.empty()) {
    // Large book without the fallback index (heap guard): exact miss pays
    // one sequential scan so case/file-name disagreement still resolves.
    toc_href::HrefMatcher matcher(target);
    spineFile.seek(0);
    for (int i = 0; i < spineCount; i++) {
      SpineEntry spineEntry;
      if (!readSpineEntry(spineFile, spineEntry)) {
        LOG_ERR("BMC", "Spine tmp file is truncated while resolving TOC href");
        buildIoFailed = true;
        return;
      }
      matcher.consider(i, FsHelpers::normalisePath(spineEntry.href));
    }
    spineIndex = static_cast<int16_t>(matcher.result());
  }

  if (spineIndex == -1) {
    LOG_DBG("BMC", "createTocEntry: Could not find spine item for TOC href %s", target.c_str());
  }

  // Compose the title to NFC at index time so the cache stores precomposed glyphs;
  // device fonts have no combining-mark positioning, so NFD titles render broken.
  // Cleaned as well (see cleanChapterTitle): no trailing newline/control/
  // replacement char is stored for new caches.
  const TocEntry entry(cleanChapterTitle(utf8ComposeNfc(title)), target, anchor, level, spineIndex);
  if (passOut) {
    writeTocEntryTo(*passOut, entry);
  } else {
    writeTocEntry(tocFile, entry);
  }
  tocCount++;
  if (spineIndex >= 0) validTocCount++;
}

BookMetadataCache::TocCheckpoint BookMetadataCache::tocCheckpoint() const {
  TocCheckpoint checkpoint;
  checkpoint.tocCount = tocCount;
  checkpoint.validTocCount = validTocCount;
  checkpoint.filePosition = static_cast<uint32_t>(passOut ? passOut->position() : tocFile.position());
  return checkpoint;
}

bool BookMetadataCache::rollbackToc(const TocCheckpoint& checkpoint) {
  if (!buildMode || !tocFile) return false;
  // Flush first so the truncate below cuts real bytes, not a buffered tail
  // that would be written back over the rolled-back position on flush.
  const bool flushed = !passOut || passOut->flush();
  passOut.reset();
  if (!flushed || !tocFile.truncate(checkpoint.filePosition) || !tocFile.seek(checkpoint.filePosition)) {
    LOG_ERR("BMC", "TOC rollback to %u bytes failed", static_cast<unsigned>(checkpoint.filePosition));
    buildIoFailed = true;
    return false;
  }
  tocCount = checkpoint.tocCount;
  validTocCount = checkpoint.validTocCount;
  passOut = makeUniqueNoThrow<serialization::BufferedFileWriter>(tocFile, BUILD_IO_BUFFER_SIZE);
  LOG_DBG("BMC", "Rolled TOC back to %d entries", tocCount);
  return true;
}

/* ============= READING / LOADING FUNCTIONS ================ */

bool BookMetadataCache::load() {
  if (!Storage.openFileForRead("BMC", cachePath + bookBinFile, bookFile)) {
    return false;
  }

  uint8_t version = 0;
  if (!serialization::readPod(bookFile, version)) {
    invalidateCorruptCache();
    return false;
  }
  if (version != BOOK_CACHE_VERSION) {
    LOG_DBG("BMC", "Cache version mismatch: expected %d, got %d", BOOK_CACHE_VERSION, version);
    invalidateCorruptCache();
    return false;
  }

  uint32_t nextLutOffset = 0;
  uint16_t nextSpineCount = 0;
  uint16_t nextTocCount = 0;
  uint64_t stampedSize = 0;
  uint32_t stampedMtime = 0;
  if (!serialization::readPod(bookFile, nextLutOffset) || !serialization::readPod(bookFile, nextSpineCount) ||
      !serialization::readPod(bookFile, nextTocCount) || !serialization::readPod(bookFile, stampedSize) ||
      !serialization::readPod(bookFile, stampedMtime)) {
    LOG_ERR("BMC", "Cache header is truncated");
    invalidateCorruptCache();
    return false;
  }

  // Source identity: same path, different book (size changed, or mtime
  // changed when both sides have one) means every derived cache describes
  // the previous edition. Reject before trusting spine/TOC; the caller
  // drops sections/CSS/covers on sourceChanged(). A source that cannot be
  // opened is not proof of change — fail without deleting the cache.
  sourceChanged_ = false;
  if (!sourcePath.empty() && stampedSize != 0) {
    uint64_t currentSize = 0;
    uint32_t currentMtime = 0;
    if (!statSource(sourcePath, currentSize, currentMtime)) {
      LOG_ERR("BMC", "Source book unreadable, cache not trusted: %s", sourcePath.c_str());
      bookFile.close();
      return false;
    }
    if (currentSize != stampedSize ||
        (stampedMtime != 0 && currentMtime != 0 && currentMtime != stampedMtime)) {
      LOG_INF("BMC", "Source changed (size %llu->%llu, mtime %u->%u), invalidating cache: %s",
              static_cast<unsigned long long>(stampedSize), static_cast<unsigned long long>(currentSize),
              static_cast<unsigned>(stampedMtime), static_cast<unsigned>(currentMtime), sourcePath.c_str());
      sourceChanged_ = true;
      invalidateCorruptCache();
      return false;
    }
  }

  BookMetadata nextMetadata;
  if (!serialization::readString(bookFile, nextMetadata.title, serialization::MAX_TEXT_BYTES) ||
      !serialization::readString(bookFile, nextMetadata.author, serialization::MAX_TEXT_BYTES) ||
      !serialization::readString(bookFile, nextMetadata.language, serialization::MAX_TEXT_BYTES) ||
      !serialization::readString(bookFile, nextMetadata.coverItemHref, serialization::MAX_PATH_BYTES) ||
      !serialization::readString(bookFile, nextMetadata.textReferenceHref, serialization::MAX_PATH_BYTES)) {
    LOG_ERR("BMC", "Cache metadata is truncated or oversized");
    invalidateCorruptCache();
    return false;
  }

  const uint32_t lutSize = (static_cast<uint32_t>(nextSpineCount) + nextTocCount) * sizeof(uint32_t);
  const size_t fileSize = bookFile.size();
  if (nextLutOffset > fileSize || lutSize > fileSize - nextLutOffset) {
    LOG_ERR("BMC", "Cache LUT is outside the file");
    invalidateCorruptCache();
    return false;
  }

  // Cache cumulative spine sizes in RAM. The progress bar (every render) and percent
  // jumps otherwise pay 2 seeks + a heap-allocating SpineEntry read per access. Spine
  // entries are stored contiguously in index order immediately after the LUTs, so read
  // them in a single sequential pass.
  std::unique_ptr<uint32_t[]> nextCumulativeSizes;
  uint16_t nextCumulativeSizeCount = 0;
  if (nextSpineCount > 0 && nextSpineCount <= MAX_CUMULATIVE_SIZE_CACHE_ITEMS) {
    auto sizes = makeUniqueNoThrow<uint32_t[]>(nextSpineCount);
    if (sizes) {
      if (!bookFile.seek(nextLutOffset + lutSize)) {
        LOG_ERR("BMC", "Could not seek to cache spine data");
        invalidateCorruptCache();
        return false;
      }
      for (uint16_t i = 0; i < nextSpineCount; i++) {
        if (!readSpineCumulativeSize(bookFile, sizes[i])) {
          LOG_ERR("BMC", "Cache spine entry %u is truncated", i);
          invalidateCorruptCache();
          return false;
        }
      }
      nextCumulativeSizeCount = nextSpineCount;
      nextCumulativeSizes = std::move(sizes);
    } else {
      LOG_ERR("BMC", "OOM caching %u cumulative spine sizes", nextSpineCount);
    }
  }

  lutOffset = nextLutOffset;
  spineCount = nextSpineCount;
  tocCount = nextTocCount;
  coreMetadata = std::move(nextMetadata);
  cumulativeSizes = std::move(nextCumulativeSizes);
  cumulativeSizeCount = nextCumulativeSizeCount;
  loaded = true;
  LOG_DBG("BMC", "Loaded cache data: %d spine, %d TOC entries", spineCount, tocCount);
  return true;
}

bool BookMetadataCache::getCumulativeSize(const int index, uint32_t& size) const {
  if (!cumulativeSizes || index < 0 || index >= cumulativeSizeCount) return false;
  size = cumulativeSizes[index];
  return true;
}

BookMetadataCache::SpineEntry BookMetadataCache::getSpineEntry(const int index) {
  if (!loaded) {
    LOG_ERR("BMC", "getSpineEntry called but cache not loaded");
    return {};
  }

  if (index < 0 || index >= static_cast<int>(spineCount)) {
    LOG_ERR("BMC", "getSpineEntry index %d out of range", index);
    return {};
  }

  // Seek to spine LUT item, read from LUT and get out data
  uint32_t spineEntryPos = 0;
  if (!bookFile.seek(lutOffset + sizeof(uint32_t) * index) || !serialization::readPod(bookFile, spineEntryPos) ||
      spineEntryPos >= bookFile.size() || !bookFile.seek(spineEntryPos)) {
    LOG_ERR("BMC", "Invalid spine LUT entry %d", index);
    invalidateCorruptCache();
    return {};
  }
  SpineEntry entry;
  if (!readSpineEntry(bookFile, entry)) {
    LOG_ERR("BMC", "Spine cache entry %d is truncated", index);
    invalidateCorruptCache();
    return {};
  }
  return entry;
}

BookMetadataCache::TocEntry BookMetadataCache::getTocEntry(const int index) {
  if (!loaded) {
    LOG_ERR("BMC", "getTocEntry called but cache not loaded");
    return {};
  }

  if (index < 0 || index >= static_cast<int>(tocCount)) {
    LOG_ERR("BMC", "getTocEntry index %d out of range", index);
    return {};
  }

  // Seek to TOC LUT item, read from LUT and get out data
  uint32_t tocEntryPos = 0;
  if (!bookFile.seek(lutOffset + sizeof(uint32_t) * spineCount + sizeof(uint32_t) * index) ||
      !serialization::readPod(bookFile, tocEntryPos) || tocEntryPos >= bookFile.size() || !bookFile.seek(tocEntryPos)) {
    LOG_ERR("BMC", "Invalid TOC LUT entry %d", index);
    invalidateCorruptCache();
    return {};
  }
  TocEntry entry;
  if (!readTocEntry(bookFile, entry)) {
    LOG_ERR("BMC", "TOC cache entry %d is truncated", index);
    invalidateCorruptCache();
    return {};
  }
  // Display-layer cleaning for caches written before createTocEntry cleaned
  // titles (old book.bin, or one built from an old chapters.bin): shows
  // correctly with no version bump / re-parse. New caches are already clean,
  // so this is a no-op copy for them.
  entry.title = cleanChapterTitle(entry.title);
  return entry;
}

bool BookMetadataCache::readSpineEntry(HalFile& file, SpineEntry& entry) const {
  return readSpineEntryFrom(file, entry);
}

bool BookMetadataCache::readTocEntry(HalFile& file, TocEntry& entry) const { return readTocEntryFrom(file, entry); }

void BookMetadataCache::invalidateCorruptCache() {
  bookFile.close();
  loaded = false;
  cumulativeSizes.reset();
  cumulativeSizeCount = 0;
  Storage.remove((cachePath + bookBinFile).c_str());
}
