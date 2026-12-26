#pragma once
#include <CancelCheck.h>
#include <ContentProtection.h>
#include <Print.h>

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "Epub/BookMetadataCache.h"
#include "Epub/css/CssParser.h"

class ZipFile;

using EpubLoadProgress = LoadProgress;

class Epub {
  // the ncx file (EPUB 2)
  std::string tocNcxItem;
  // the nav file (EPUB 3)
  std::string tocNavItem;
  // where is the EPUBfile?
  std::string filepath;
  // the base path for items in the EPUB file
  std::string contentBasePath;
  // Uniq cache key based on filepath
  std::string cachePath;
  // Spine and TOC cache
  std::unique_ptr<BookMetadataCache> bookMetadataCache;
  // CSS parser for styling
  std::unique_ptr<CssParser> cssParser;
  // CSS files
  std::vector<std::string> cssFiles;
  // Central-directory facts for cssFiles, captured during the single
  // discovery enumeration so parseCssFiles needs neither a second scan
  // (dedup) nor a per-file size lookup. Keyed by path hash + length.
  struct CssEntryInfo {
    uint64_t pathHash = 0;
    uint64_t contentKey = 0;  // crc32 << 32 | compressedSize
    uint32_t uncompressedSize = 0;
    uint16_t pathLen = 0;
  };
  std::vector<CssEntryInfo> cssEntryInfo;
  // Optional encrypted-entry accessor. Entries are decoded in memory and stay
  // encrypted at rest. Null when the accessor is not needed or unavailable.
  std::unique_ptr<freeink::content::ContentDecryptor> decryptor;
  // User-presentable reason the encrypted-entry accessor could not be opened.
  std::string protectionError;
  // Set when load()'s progress callback cancelled the first-open build.
  bool loadCancelled_ = false;

  bool findContentOpfFile(std::string* contentOpfFile, ZipFile* sharedZip = nullptr) const;
  bool parseContentOpf(BookMetadataCache::BookMetadata& bookMetadata, bool writeSpineEntries = true,
                       bool metadataOnly = false, ZipFile* sharedZip = nullptr);
  // coverSearchComplete=false when discovery itself failed (unreadable OPF,
  // protection unavailable) rather than finding no cover; such failures must
  // not write the versioned failure marker.
  bool generateThumbBmpForCover(int height, const std::string& coverImageHref, bool coverSearchComplete = true) const;
  // Cached coverItemHref, re-reading the OPF when it is empty (older caches
  // predate the guide/first-spine fallback); TXT/MD look for a same-name
  // companion image afresh so one added after indexing is picked up.
  std::string resolveCoverItemHref(bool* coverSearchComplete = nullptr);
  bool openProtection();
  bool parseTocNcxFile(ZipFile* sharedZip = nullptr) const;
  bool parseTocNavFile(ZipFile* sharedZip = nullptr) const;
  void discoverCssFilesFromZip(ZipFile* sharedZip = nullptr);
  CssParser::ParseResult parseCssFiles(CssParser::CacheStatus existingCacheStatus, ZipFile* sharedZip = nullptr,
                                       EpubLoadProgress progress = {}) const;
  // readItemContentsToStream/getItemSize through an already-open archive:
  // one open + EOCD scan + cursor for the whole first-open build instead
  // of a fresh ZipFile (open, EOCD scan, central-dir scan) per item.
  bool readItemToStreamShared(const std::string& itemHref, Print& out, size_t chunkSize, ZipFile* sharedZip) const;
  bool getItemSizeShared(const std::string& itemHref, size_t* size, ZipFile* sharedZip) const;

 public:
  explicit Epub(std::string filepath, const std::string& cacheDir);
  ~Epub() = default;
  std::string& getBasePath() { return contentBasePath; }
  bool load(bool buildIfMissing = true, bool skipLoadingCss = false, EpubLoadProgress progress = {});
  bool loadMetadata(std::string& title, std::string& author);
  bool clearCache() const;
  void setupCacheDir() const;
  const std::string& getCachePath() const;
  const std::string& getPath() const;
  // Empty unless the encrypted-entry accessor failed to open.
  const std::string& getProtectionError() const { return protectionError; }
  bool loadCancelled() const { return loadCancelled_; }
  const std::string& getTitle() const;
  const std::string& getAuthor() const;
  const std::string& getLanguage() const;
  std::string getCoverOverridePath() const;
  bool hasCoverOverride() const;
  std::string getCoverBmpPath(bool cropped = false, bool originalThresholds = false) const;
  bool generateCoverBmp(bool cropped = false, bool originalThresholds = false);
  std::string getThumbBmpPath() const;
  std::string getThumbBmpPath(int height) const;
  bool generateThumbBmp(int height);
  // Locate the cover without building spine, TOC, or reading caches.
  bool generateThumbBmpFromSource(int height);
  uint8_t* readItemContentsToBytes(const std::string& itemHref, size_t* size = nullptr,
                                   bool trailingNullByte = false) const;
  bool readItemContentsToStream(const std::string& itemHref, Print& out, size_t chunkSize, bool allowEarlyStop = false,
                                size_t psramChunkSize = 0, CancelCheck cancellation = {}) const;
  // Extract an item to a file on SD. On failure the partial file is removed.
  bool extractItemToFile(const std::string& itemHref, const std::string& destPath, CancelCheck cancellation = {}) const;
  bool getItemSize(const std::string& itemHref, size_t* size) const;
  BookMetadataCache::SpineEntry getSpineItem(int spineIndex) const;
  BookMetadataCache::TocEntry getTocItem(int tocIndex) const;
  int getSpineItemsCount() const;
  int getTocItemsCount() const;
  int getSpineIndexForTocIndex(int tocIndex) const;
  int getTocIndexForSpineIndex(int spineIndex) const;
  size_t getCumulativeSpineItemSize(int spineIndex) const;
  int getSpineIndexForTextReference() const;

  size_t getBookSize() const;
  float calculateProgress(int currentSpineIndex, float currentSpineRead) const;
  CssParser* getCssParser() const { return cssParser.get(); }
  int resolveHrefToSpineIndex(const std::string& href) const;
};
