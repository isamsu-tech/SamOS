#pragma once

#include <BufferedFile.h>
#include <HalStorage.h>

#include <algorithm>
#include <deque>
#include <memory>
#include <string>

class ZipFile;

class BookMetadataCache {
 public:
  struct BookMetadata {
    std::string title;
    std::string author;
    std::string language;
    std::string coverItemHref;
    std::string textReferenceHref;
  };

  struct SpineEntry {
    std::string href;
    uint32_t cumulativeSize;
    int16_t tocIndex;

    SpineEntry() : cumulativeSize(0), tocIndex(-1) {}
    SpineEntry(std::string href, const uint32_t cumulativeSize, const int16_t tocIndex)
        : href(std::move(href)), cumulativeSize(cumulativeSize), tocIndex(tocIndex) {}
  };

  struct TocEntry {
    std::string title;
    std::string href;
    std::string anchor;
    uint8_t level;
    int16_t spineIndex;

    TocEntry() : level(0), spineIndex(-1) {}
    TocEntry(std::string title, std::string href, std::string anchor, const uint8_t level, const int16_t spineIndex)
        : title(std::move(title)),
          href(std::move(href)),
          anchor(std::move(anchor)),
          level(level),
          spineIndex(spineIndex) {}
  };

 private:
  std::string cachePath;
  // Source book identity (SamOS v1.2): the cache directory is keyed by path
  // hash alone, so replacing a book at the same path (new edition copied
  // over the old) used to serve the old spine/TOC forever. When the caller
  // sets the source path, load() compares the size+mtime stamped into
  // book.bin at build time against the file now on the card and rejects a
  // mismatch as sourceChanged() so the caller can also drop section/CSS/
  // cover caches derived from the old edition. Empty = legacy caller, no
  // identity check.
  std::string sourcePath;
  bool sourceChanged_ = false;
  uint32_t lutOffset;
  uint16_t spineCount;
  uint16_t tocCount;
  bool loaded;
  bool buildMode;
  bool buildIoFailed = false;

  HalFile bookFile;
  // Temp file handles during build
  HalFile spineFile;
  HalFile tocFile;
  // Buffers the per-entry tmp-file writes during the OPF/TOC passes: those
  // writes interleave with zip-inflate SD reads, and unbuffered they thrash
  // SdFat's shared sector cache (one 512B transaction per 4-byte pod). One
  // wrapper serves whichever pass is active (spine, then toc).
  std::unique_ptr<serialization::BufferedFileWriter> passOut;

  // Cumulative spine sizes, cached in RAM at load() so progress/percent lookups avoid
  // two seeks and a heap-allocating SpineEntry read. The cache is bounded to 4KB.
  std::unique_ptr<uint32_t[]> cumulativeSizes;
  uint16_t cumulativeSizeCount = 0;

  // Index for fast href→spineIndex lookup (used only for large EPUBs)
  struct SpineHrefIndexEntry {
    uint64_t hrefHash;  // FNV-1a 64-bit hash
    uint16_t hrefLen;   // length for collision reduction
    int16_t spineIndex;
  };
  std::deque<SpineHrefIndexEntry> spineHrefIndex;
  bool useSpineHrefIndex = false;

  // Tolerant-match fallback index for large EPUBs (TocHref.h): hashes of the
  // ASCII-lowercased full href and file name, sorted by the full-href hash.
  // Built only when the heap guard in beginTocPass() passes; without it a
  // large book falls back to a sequential spine scan on an exact miss.
  // 24 B/spine transient during the TOC pass, freed in endTocPass().
  struct SpineHrefFallbackEntry {
    uint64_t hrefHashCI;
    uint64_t basenameHashCI;
    uint16_t hrefLen;
    uint16_t basenameLen;
    int16_t spineIndex;
    int16_t reserved = 0;
  };
  std::deque<SpineHrefFallbackEntry> spineHrefFallbackIndex;

  // TOC entries created in the current build whose href resolved to a spine
  // entry. Lets the caller tell "nav parsed but nothing in it points at the
  // spine" apart from a usable TOC and fall back to the NCX.
  uint16_t validTocCount = 0;

  // Below this, createTocEntry resolves each TOC href by scanning the spine
  // tmp file: O(spine x toc) unbuffered SD reads. Chapter-spine TXT books
  // routinely carry 100+ spines, so the exact-hash index (16 B/spine,
  // transient) must engage far earlier than the old 400.
  static constexpr uint16_t LARGE_SPINE_THRESHOLD = 64;
  // ponytail: cap the optimization; larger books fall back to SD reads.
  static constexpr uint16_t MAX_CUMULATIVE_SIZE_CACHE_ITEMS = 1024;

  // FNV-1a 64-bit hash function
  static uint64_t fnvHash64(const std::string& s) {
    uint64_t hash = 14695981039346656037ull;
    for (char c : s) {
      hash ^= static_cast<uint8_t>(c);
      hash *= 1099511628211ull;
    }
    return hash;
  }

  uint32_t writeSpineEntry(HalFile& file, const SpineEntry& entry) const;
  uint32_t writeTocEntry(HalFile& file, const TocEntry& entry) const;
  bool readSpineEntry(HalFile& file, SpineEntry& entry) const;
  bool readTocEntry(HalFile& file, TocEntry& entry) const;
  void invalidateCorruptCache();

 public:
  BookMetadata coreMetadata;

  explicit BookMetadataCache(std::string cachePath)
      : cachePath(std::move(cachePath)), lutOffset(0), spineCount(0), tocCount(0), loaded(false), buildMode(false) {}
  void setSourcePath(std::string path) { sourcePath = std::move(path); }
  // True after a load() that rejected the cache because the source file's
  // size/mtime no longer matches the stamp (vs. missing/corrupt cache).
  bool sourceChanged() const { return sourceChanged_; }
  ~BookMetadataCache() = default;

  // Building phase (stream to disk immediately)
  bool beginWrite();
  bool beginContentOpfPass();
  void createSpineEntry(const std::string& href);
  bool endContentOpfPass();
  bool beginTocPass();
  void createTocEntry(const std::string& title, const std::string& href, const std::string& anchor, uint8_t level);
  bool endTocPass();
  int getValidTocCount() const { return validTocCount; }

  // Snapshot of the TOC pass so a parsed-but-unusable TOC source (EPUB 3 nav
  // whose entries resolve to no spine item) can be rolled back before the
  // NCX is parsed into the same pass, instead of appending duplicates.
  struct TocCheckpoint {
    uint16_t tocCount = 0;
    uint16_t validTocCount = 0;
    uint32_t filePosition = 0;
  };
  TocCheckpoint tocCheckpoint() const;
  bool rollbackToc(const TocCheckpoint& checkpoint);
  bool endWrite();
  bool cleanupTmpFiles() const;

  // Post-processing to update mappings and sizes. sharedZip, when given,
  // is an already-open archive for epubPath reused for the size lookups
  // (left open; the caller owns it).
  bool buildBookBin(const std::string& epubPath, const BookMetadata& metadata, ZipFile* sharedZip = nullptr);

  // Reading phase (read mode)
  bool load();
  SpineEntry getSpineEntry(int index);
  TocEntry getTocEntry(int index);
  // Returns whether the in-RAM cache contains the requested cumulative byte size.
  bool getCumulativeSize(int index, uint32_t& size) const;
  int getSpineCount() const { return spineCount; }
  int getTocCount() const { return tocCount; }
  bool isLoaded() const { return loaded; }
};
