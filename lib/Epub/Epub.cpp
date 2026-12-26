#include "Epub.h"

#include <FsHelpers.h>
#include <HalClock.h>
#include <HalStorage.h>
#include <JpegToBmpConverter.h>
#include <Logging.h>
#include <Memory.h>
#include <PngToBmpConverter.h>
#include <Txt.h>
#include <Utf8.h>
#include <ZipFile.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "Epub/parsers/ContainerParser.h"
#include "Epub/parsers/ContentOpfParser.h"
#include "Epub/TocHref.h"
#include "Epub/parsers/TocNavParser.h"
#include "Epub/parsers/TocNcxParser.h"

namespace {
enum class CoverImageType : uint8_t { None, Jpeg, Png };

CoverImageType coverImageType(const std::string& path) {
  HalFile file;
  uint8_t prefix[8] = {};
  if (!Storage.openFileForRead("EBP", path, file) || file.fileSize64() <= sizeof(prefix) ||
      file.read(prefix, sizeof(prefix)) != static_cast<int>(sizeof(prefix))) {
    return CoverImageType::None;
  }
  static constexpr uint8_t kPngMagic[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (memcmp(prefix, kPngMagic, sizeof(kPngMagic)) == 0) return CoverImageType::Png;
  return prefix[0] == 0xFF && prefix[1] == 0xD8 && prefix[2] == 0xFF ? CoverImageType::Jpeg : CoverImageType::None;
}

template <typename JpegConvert, typename PngConvert>
bool convertCoverFile(const std::string& sourcePath, const CoverImageType type, const std::string& outputPath,
                      const char* outputKind, JpegConvert jpegConvert, PngConvert pngConvert) {
  if (type == CoverImageType::None) return false;
  const char* format = type == CoverImageType::Jpeg ? "JPG" : "PNG";
  LOG_DBG("EBP", "Generating %s BMP from %s cover image", outputKind, format);

  bool success = false;
  {
    HalFile source;
    HalFile output;
    if (Storage.openFileForRead("EBP", sourcePath, source) && Storage.openFileForWrite("EBP", outputPath, output)) {
      success = type == CoverImageType::Jpeg ? jpegConvert(source, output) : pngConvert(source, output);
    }
  }
  if (!success) {
    LOG_ERR("EBP", "Failed to generate %s BMP from %s cover image", outputKind, format);
    Storage.remove(outputPath.c_str());
  }
  return success;
}

template <typename JpegConvert, typename PngConvert>
bool convertExtractedCover(const Epub& epub, const std::string& coverHref, const std::string& outputPath,
                           const char* outputKind, JpegConvert jpegConvert, PngConvert pngConvert) {
  const std::string tempPath = epub.getCachePath() + "/.cover.img";

  if (!epub.extractItemToFile(coverHref, tempPath)) {
    LOG_ERR("EBP", "Failed to extract cover image for %s", outputKind);
    return false;
  }
  const ScopedCleanup removeTemp{[&tempPath] { Storage.remove(tempPath.c_str()); }};
  // Trust the signature, not the href: manifests legitimately point at
  // extensionless or misnamed cover images.
  return convertCoverFile(tempPath, coverImageType(tempPath), outputPath, outputKind, jpegConvert, pngConvert);
}

template <typename JpegConvert, typename PngConvert>
bool convertOverrideCover(const Epub& epub, const std::string& outputPath, const char* outputKind,
                          JpegConvert jpegConvert, PngConvert pngConvert) {
  const std::string sourcePath = epub.getCoverOverridePath();
  return convertCoverFile(sourcePath, coverImageType(sourcePath), outputPath, outputKind, jpegConvert, pngConvert);
}

// A cached cover counts only when it has bytes. The legacy failure marker
// was an empty thumb_<height>.bmp treated as terminal forever; empty files
// are now deleted so generation retries under the current logic.
bool coverFileReady(const std::string& path) {
  HalFile file;
  if (!Storage.openFileForRead("EBP", path, file)) return false;
  if (file.fileSize64() > 0) return true;
  file.close();
  Storage.remove(path.c_str());
  return false;
}

// Versioned failure marker: written only after the current cover logic
// (OPF re-read + guide/first-spine fallback) still finds nothing usable, so
// coverless books are not re-parsed on every shelf/home visit. The thumb_
// prefix keeps it in the source-changed cleanup sweep in load().
//
// v3 markers expire instead of blocking forever (v2 was terminal: one
// transient conversion failure -- OOM, SD hiccup, a cover format the
// converter then choked on -- hid the cover until the book file changed).
// Content is "<reason> <epoch>": 'N' = no cover found (retry after 7 days),
// 'C' = cover found but conversion failed (retry after 1 day, it may have
// been transient). A legacy .failv2 marker is ignored, so upgrading retries
// every previously-marked book once. Epoch 0 (clock unset when written)
// expires as soon as the clock is valid; while the clock stays unset the
// marker is honoured so coverless books are not re-parsed on every visit.
std::string coverFailureMarkerPath(const std::string& thumbPath) { return thumbPath + ".failv3"; }
std::string legacyCoverFailureMarkerPath(const std::string& thumbPath) { return thumbPath + ".failv2"; }

bool coverFailureMarked(const std::string& thumbPath) {
  HalFile marker;
  if (!Storage.openFileForRead("EBP", coverFailureMarkerPath(thumbPath), marker)) return false;
  char buf[32] = {};
  const int read = marker.read(reinterpret_cast<uint8_t*>(buf), sizeof(buf) - 1);
  if (read <= 0) return false;  // unreadable/empty marker: retry, rewrite on failure
  if (!halClock.hasValidTime()) return true;
  const long long epoch = strtoll(buf + 1, nullptr, 10);
  const long long now = static_cast<long long>(halClock.nowUtc());
  if (epoch <= 0 || now < epoch) return false;
  const long long retryAfterSec = (buf[0] == 'C' ? 1 : 7) * 24 * 60 * 60;
  return now - epoch < retryAfterSec;
}

void writeCoverFailureMarker(const std::string& thumbPath, const bool conversionFailed) {
  Storage.remove(legacyCoverFailureMarkerPath(thumbPath).c_str());
  HalFile marker;
  if (!Storage.openFileForWrite("EBP", coverFailureMarkerPath(thumbPath), marker)) return;
  char buf[32];
  const long long epoch = halClock.hasValidTime() ? static_cast<long long>(halClock.nowUtc()) : 0;
  const int len = snprintf(buf, sizeof(buf), "%c %lld", conversionFailed ? 'C' : 'N', epoch);
  if (len > 0) marker.write(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(len));
}

void clearCoverFailureMarker(const std::string& thumbPath) {
  Storage.remove(coverFailureMarkerPath(thumbPath).c_str());
  Storage.remove(legacyCoverFailureMarkerPath(thumbPath).c_str());
}

// First JPG/PNG reference in an XHTML page (guide cover page or first spine
// page), resolved against the page's folder. Only a bounded prefix is read:
// a first chapter can be megabytes, and its first image is what we want.
std::string firstImageHrefInPage(const Epub& epub, const std::string& pageHref) {
  struct PrefixSink final : Print {
    size_t cap = 256 * 1024;
    std::string data;
    size_t write(const uint8_t byte) override { return write(&byte, 1); }
    size_t write(const uint8_t* buffer, const size_t size) override {
      const size_t take = std::min(size, cap - data.size());
      data.append(reinterpret_cast<const char*>(buffer), take);
      return take;
    }
  };
  PrefixSink sink;
  if (!epub.readItemContentsToStream(pageHref, sink, 4096, /*allowEarlyStop=*/true) && sink.data.empty()) {
    return "";
  }
  const std::string& html = sink.data;

  std::string pageBase;
  const auto lastSlash = pageHref.rfind('/');
  if (lastSlash != std::string::npos) pageBase = pageHref.substr(0, lastSlash + 1);

  struct Pattern {
    const char* prefix;
    bool requireImageExtension;  // href= also matches links; src/xlink are images
  };
  static constexpr Pattern kPatterns[] = {
      {"xlink:href=\"", false}, {"xlink:href='", false}, {"src=\"", false},
      {"src='", false},         {"href=\"", true},        {"href='", true},
  };

  size_t pos = 0;
  while (pos < html.size()) {
    size_t best = std::string::npos;
    const Pattern* bestPattern = nullptr;
    for (const Pattern& pattern : kPatterns) {
      const size_t found = html.find(pattern.prefix, pos);
      if (found != std::string::npos && (best == std::string::npos || found < best)) {
        best = found;
        bestPattern = &pattern;
      }
    }
    if (bestPattern == nullptr) break;
    const size_t refStart = best + strlen(bestPattern->prefix);
    const char quote = bestPattern->prefix[strlen(bestPattern->prefix) - 1];
    const size_t refEnd = html.find(quote, refStart);
    if (refEnd == std::string::npos) break;
    pos = refEnd + 1;

    std::string ref = html.substr(refStart, refEnd - refStart);
    const size_t fragment = ref.find_first_of("#?");
    if (fragment != std::string::npos) ref.resize(fragment);
    if (ref.empty() || ref.find("://") != std::string::npos || ref.rfind("data:", 0) == 0) continue;
    // Cover conversion supports JPG/PNG only; skip GIF/SVG so an unsupported
    // first image does not block a later supported one. Extensionless
    // src/xlink refs are accepted and sniffed after extraction.
    if (bestPattern->requireImageExtension && !FsHelpers::hasPngExtension(ref) && !FsHelpers::hasJpgExtension(ref)) {
      continue;
    }
    if (!bestPattern->requireImageExtension && ref.find('.') != std::string::npos &&
        !FsHelpers::hasPngExtension(ref) && !FsHelpers::hasJpgExtension(ref)) {
      continue;
    }
    if (ref[0] == '/') return FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(ref.substr(1)));
    return FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(pageBase + ref));
  }
  return "";
}
}  // namespace

Epub::Epub(std::string filepath, const std::string& cacheDir) : filepath(std::move(filepath)) {
  cachePath = cacheDir + "/epub_" + std::to_string(std::hash<std::string>{}(this->filepath));
}

bool Epub::findContentOpfFile(std::string* contentOpfFile, ZipFile* sharedZip) const {
  const auto containerPath = "META-INF/container.xml";
  size_t containerSize;

  // Get file size without loading it all into heap
  const bool sizeFound = sharedZip ? sharedZip->getInflatedFileSize(containerPath, &containerSize)
                                   : getItemSize(containerPath, &containerSize);
  if (!sizeFound) {
    LOG_ERR("EBP", "Could not find or size META-INF/container.xml");
    return false;
  }

  ContainerParser containerParser(containerSize);

  if (!containerParser.setup()) {
    return false;
  }

  // Stream read (reusing your existing stream logic)
  const bool read = sharedZip ? sharedZip->readFileToStream(containerPath, containerParser, 512)
                              : readItemContentsToStream(containerPath, containerParser, 512);
  if (!read) {
    LOG_ERR("EBP", "Could not read META-INF/container.xml");
    return false;
  }

  // Extract the result
  if (containerParser.fullPath.empty()) {
    LOG_ERR("EBP", "Could not find valid rootfile in container.xml");
    return false;
  }

  *contentOpfFile = std::move(containerParser.fullPath);
  return true;
}

bool Epub::parseContentOpf(BookMetadataCache::BookMetadata& bookMetadata, const bool writeSpineEntries,
                           const bool metadataOnly, ZipFile* sharedZip) {
  std::string contentOpfFilePath;
  if (!findContentOpfFile(&contentOpfFilePath, sharedZip)) {
    LOG_ERR("EBP", "Could not find content.opf in zip");
    return false;
  }

  contentBasePath = contentOpfFilePath.substr(0, contentOpfFilePath.find_last_of('/') + 1);

  LOG_DBG("EBP", "Parsing content.opf: %s", contentOpfFilePath.c_str());

  size_t contentOpfSize;
  const bool sizeFound = sharedZip ? sharedZip->getInflatedFileSize(contentOpfFilePath.c_str(), &contentOpfSize)
                                   : getItemSize(contentOpfFilePath, &contentOpfSize);
  if (!sizeFound) {
    LOG_ERR("EBP", "Could not get size of content.opf");
    return false;
  }

  ContentOpfParser opfParser(getCachePath(), getBasePath(), contentOpfSize,
                             writeSpineEntries ? bookMetadataCache.get() : nullptr, metadataOnly);
  if (!opfParser.setup()) {
    LOG_ERR("EBP", "Could not setup content.opf parser");
    return false;
  }

  const bool read = sharedZip ? sharedZip->readFileToStream(contentOpfFilePath.c_str(), opfParser, 1024, metadataOnly)
                              : readItemContentsToStream(contentOpfFilePath, opfParser, 1024, metadataOnly);
  if (!read) {
    LOG_ERR("EBP", "Could not read content.opf");
    return false;
  }

  // Grab data from opfParser into epub. Normalize titles to NFC so NFD (combining
  // mark) text renders correctly — the device fonts have no mark positioning.
  bookMetadata.title = utf8ComposeNfc(opfParser.title);
  bookMetadata.author = utf8ComposeNfc(opfParser.author);
  bookMetadata.language = opfParser.language;

  if (metadataOnly) {
    LOG_DBG("EBP", "Successfully parsed package metadata");
    return true;
  }

  bookMetadata.coverItemHref = opfParser.coverItemHref;

  // Cover fallbacks when metadata/properties named no image: a meta cover
  // wrapper page or direct image path first (the book did declare a cover),
  // then the guide's cover page, then the first image on the first spine
  // page (many EPUBs simply open with a full-page cover image and declare
  // nothing).
  if (bookMetadata.coverItemHref.empty() && !opfParser.metaCoverPageHref.empty()) {
    bookMetadata.coverItemHref = firstImageHrefInPage(*this, opfParser.metaCoverPageHref);
    if (!bookMetadata.coverItemHref.empty()) {
      LOG_DBG("EBP", "Found cover image from meta cover page: %s", bookMetadata.coverItemHref.c_str());
    }
  }
  if (bookMetadata.coverItemHref.empty() && !opfParser.metaCoverDirectHref.empty()) {
    bookMetadata.coverItemHref = opfParser.metaCoverDirectHref;
    LOG_DBG("EBP", "Found cover image from meta cover path: %s", bookMetadata.coverItemHref.c_str());
  }
  if (bookMetadata.coverItemHref.empty() && !opfParser.guideCoverPageHref.empty()) {
    bookMetadata.coverItemHref = firstImageHrefInPage(*this, opfParser.guideCoverPageHref);
    if (!bookMetadata.coverItemHref.empty()) {
      LOG_DBG("EBP", "Found cover image from guide: %s", bookMetadata.coverItemHref.c_str());
    }
  }
  if (bookMetadata.coverItemHref.empty() && !opfParser.firstSpineIdref.empty()) {
    // The manifest preceded the spine, so resolving the first spine idref
    // takes a second OPF pass; it runs only for coverless books and keeps
    // no manifest state in RAM. Cache stays null so spine entries are not
    // written twice during a first-open build.
    ContentOpfParser spineParser(getCachePath(), getBasePath(), contentOpfSize, nullptr);
    spineParser.wantedItemId = opfParser.firstSpineIdref;
    const bool spineRead =
        spineParser.setup() &&
        (sharedZip ? sharedZip->readFileToStream(contentOpfFilePath.c_str(), spineParser, 1024)
                   : readItemContentsToStream(contentOpfFilePath, spineParser, 1024));
    if (spineRead && !spineParser.wantedItemHref.empty() &&
        spineParser.wantedItemHref != opfParser.guideCoverPageHref) {
      // The first spine item can be the cover image itself, not a page.
      bookMetadata.coverItemHref =
          FsHelpers::hasJpgExtension(spineParser.wantedItemHref) ||
                  FsHelpers::hasPngExtension(spineParser.wantedItemHref)
              ? spineParser.wantedItemHref
              : firstImageHrefInPage(*this, spineParser.wantedItemHref);
      if (!bookMetadata.coverItemHref.empty()) {
        LOG_DBG("EBP", "Found cover image on first spine page: %s", bookMetadata.coverItemHref.c_str());
      }
    }
  }

  bookMetadata.textReferenceHref = opfParser.textReferenceHref;

  if (!opfParser.tocNcxPath.empty()) {
    tocNcxItem = opfParser.tocNcxPath;
  }

  if (!opfParser.tocNavPath.empty()) {
    tocNavItem = opfParser.tocNavPath;
  }

  if (!opfParser.cssFiles.empty()) {
    cssFiles = opfParser.cssFiles;
  }

  LOG_DBG("EBP", "Successfully parsed content.opf");
  return true;
}

bool Epub::parseTocNcxFile(ZipFile* sharedZip) const {
  // the ncx file should have been specified in the content.opf file
  if (tocNcxItem.empty()) {
    LOG_DBG("EBP", "No ncx file specified");
    return false;
  }

  LOG_DBG("EBP", "Parsing toc ncx file: %s", tocNcxItem.c_str());

  size_t ncxSize;
  if (!getItemSizeShared(tocNcxItem, &ncxSize, sharedZip)) {
    LOG_ERR("EBP", "Could not get size of toc ncx file");
    return false;
  }

  // NCX content srcs are relative to the NCX file itself, not to the OPF:
  // an NCX in a subfolder (or the OPF in one) otherwise resolves every
  // chapter href to a path that matches no spine entry. Same rule the nav
  // parser below already follows.
  const std::string ncxContentBasePath = tocNcxItem.substr(0, tocNcxItem.find_last_of('/') + 1);
  TocNcxParser ncxParser(ncxContentBasePath, ncxSize, bookMetadataCache.get());

  if (!ncxParser.setup()) {
    LOG_ERR("EBP", "Could not setup toc ncx parser");
    return false;
  }

  // Stream the decompressed NCX straight into the parser instead of round-tripping
  // through a temp file on the SD card (decompress -> write -> reopen -> reread -> delete).
  if (!readItemToStreamShared(tocNcxItem, ncxParser, 1024, sharedZip)) {
    LOG_ERR("EBP", "Could not read toc ncx file");
    return false;
  }

  LOG_DBG("EBP", "Parsed TOC items");
  return true;
}

bool Epub::parseTocNavFile(ZipFile* sharedZip) const {
  // the nav file should have been specified in the content.opf file (EPUB 3)
  if (tocNavItem.empty()) {
    LOG_DBG("EBP", "No nav file specified");
    return false;
  }

  LOG_DBG("EBP", "Parsing toc nav file: %s", tocNavItem.c_str());

  size_t navSize;
  if (!getItemSizeShared(tocNavItem, &navSize, sharedZip)) {
    LOG_ERR("EBP", "Could not get size of toc nav file");
    return false;
  }

  // Note: We can't use `contentBasePath` here as the nav file may be in a different folder to the content.opf
  // and the HTMLX nav file will have hrefs relative to itself
  const std::string navContentBasePath = tocNavItem.substr(0, tocNavItem.find_last_of('/') + 1);
  TocNavParser navParser(navContentBasePath, navSize, bookMetadataCache.get());

  if (!navParser.setup()) {
    LOG_ERR("EBP", "Could not setup toc nav parser");
    return false;
  }

  // Stream the decompressed nav document straight into the parser instead of round-tripping
  // through a temp file on the SD card (decompress -> write -> reopen -> reread -> delete).
  if (!readItemToStreamShared(tocNavItem, navParser, 1024, sharedZip)) {
    LOG_ERR("EBP", "Could not read toc nav file");
    return false;
  }

  LOG_DBG("EBP", "Parsed TOC nav items");
  return true;
}

void Epub::discoverCssFilesFromZip(ZipFile* sharedZip) {
  const std::string& opfDir = contentBasePath;
  ZipFile ownZip(filepath);
  ZipFile& zf = sharedZip ? *sharedZip : ownZip;

  // Membership by sorted path hash: the old linear std::find over cssFiles
  // made discovery O(cssEntries x cssFiles) string compares on books with
  // a stylesheet per chapter.
  std::vector<uint64_t> knownHashes;
  knownHashes.reserve(cssFiles.size());
  for (const auto& cssPath : cssFiles) {
    knownHashes.push_back(ZipFile::fnvHash64(cssPath.data(), cssPath.size()));
  }
  std::sort(knownHashes.begin(), knownHashes.end());
  cssEntryInfo.clear();

  if (!zf.enumerateFileEntries(
          [&](std::string_view filePath, uint32_t crc32, uint32_t compressedSize, uint32_t uncompressedSize) {
            if (!FsHelpers::hasCssExtension(filePath)) {
              return;
            }
            const uint64_t pathHash = ZipFile::fnvHash64(filePath.data(), filePath.size());
            const bool known = std::binary_search(knownHashes.begin(), knownHashes.end(), pathHash);
            if (!known) {
              if (!opfDir.empty() && filePath.find(opfDir) != 0) {
                return;
              }
              LOG_DBG("EBP", "Discovered CSS file via ZIP enumeration: %.*s", (int)filePath.size(), filePath.data());
              cssFiles.emplace_back(filePath);
            }
            // Record the central-directory facts parseCssFiles needs
            // (dedup key + size cap) so it never rescans the directory.
            CssEntryInfo info;
            info.pathHash = pathHash;
            info.contentKey = (static_cast<uint64_t>(crc32) << 32) | compressedSize;
            info.uncompressedSize = uncompressedSize;
            info.pathLen = static_cast<uint16_t>(filePath.size());
            cssEntryInfo.push_back(info);
          })) {
    LOG_ERR("EBP", "Failed to enumerate ZIP file paths for CSS discovery");
  }
}

namespace {
// Print sink feeding inflated CSS bytes straight into the parser.
struct CssParseSink : Print {
  CssParser& parser;
  explicit CssParseSink(CssParser& parser) : parser(parser) {}
  size_t write(uint8_t byte) override {
    parser.feedParseBytes(&byte, 1);
    return 1;
  }
  size_t write(const uint8_t* data, size_t length) override {
    parser.feedParseBytes(data, length);
    return length;
  }
};
}  // namespace

CssParser::ParseResult Epub::parseCssFiles(const CssParser::CacheStatus existingCacheStatus, ZipFile* sharedZip,
                                           EpubLoadProgress progress) const {
  // Maximum CSS file size we'll attempt to parse (uncompressed)
  // Larger files risk memory exhaustion on ESP32
  constexpr size_t MAX_CSS_FILE_SIZE = 128 * 1024;  // 128KB
  // Minimum heap required before attempting CSS parsing
#if defined(SAMOS_LEGACY_PRODUCT) && defined(BOARD_HAS_PSRAM)
  // SamOS sends every allocation over 256 bytes to PSRAM, so parsing draws far less
  // internal heap than on the no-PSRAM boards this gate was sized for. At 64 KB a
  // book with hundreds of stylesheets never parsed and retried on every open (~1 s).
  // Still checked before each file, so a starved parse stops cleanly.
  constexpr size_t MIN_HEAP_FOR_CSS_PARSING = 40 * 1024;
#else
  constexpr size_t MIN_HEAP_FOR_CSS_PARSING = 64 * 1024;  // 64KB
#endif

  if (cssFiles.empty()) {
    LOG_DBG("EBP", "No CSS files to parse, but CssParser created for inline styles");
  }

  LOG_DBG("EBP", "CSS files to parse: %zu", cssFiles.size());

  const bool hasPartialCache = existingCacheStatus == CssParser::CacheStatus::Partial;
  cssParser->clear();

  // Some converters emit one byte-identical stylesheet per chapter (100+ .css
  // entries). Dedup by central-directory (CRC32, compressed size) and apply
  // the size cap from the facts discoverCssFilesFromZip already captured in
  // its single enumeration -- no second scan, no per-file size lookup. The
  // fallback enumeration only runs if discovery never populated the facts
  // (defensive; both load() paths discover first). Scratch allocation
  // failure degrades to parsing every stylesheet: slower, still correct.
  struct CssDedupEntry {
    uint64_t contentKey = 0;
    uint32_t uncompressedSize = 0;
    bool sizeKnown = false;
  };
  std::unique_ptr<CssDedupEntry[]> dedupEntries;
  if (!cssFiles.empty()) {
    dedupEntries = makeUniqueNoThrow<CssDedupEntry[]>(cssFiles.size());
  }
  if (dedupEntries) {
    // Path hashes computed once, not per (info x cssFiles) pair.
    auto pathHashes = makeUniqueNoThrow<uint64_t[]>(cssFiles.size());
    if (pathHashes) {
      for (size_t i = 0; i < cssFiles.size(); i++) {
        pathHashes[i] = ZipFile::fnvHash64(cssFiles[i].data(), cssFiles[i].size());
      }
    }
    const auto applyInfo = [&](const CssEntryInfo& info) {
      for (size_t i = 0; i < cssFiles.size(); i++) {
        if (cssFiles[i].size() == info.pathLen &&
            (pathHashes ? pathHashes[i] : ZipFile::fnvHash64(cssFiles[i].data(), cssFiles[i].size())) ==
                info.pathHash) {
          dedupEntries[i].contentKey = info.contentKey;
          dedupEntries[i].uncompressedSize = info.uncompressedSize;
          dedupEntries[i].sizeKnown = true;
        }
      }
    };
    if (!cssEntryInfo.empty()) {
      for (const auto& info : cssEntryInfo) applyInfo(info);
    } else {
      ZipFile ownZip(filepath);
      ZipFile& zf = sharedZip ? *sharedZip : ownZip;
      zf.enumerateFileEntries(
          [&](std::string_view entryPath, uint32_t crc32, uint32_t compressedSize, uint32_t uncompressedSize) {
            if (!FsHelpers::hasCssExtension(entryPath)) return;
            CssEntryInfo info;
            info.pathHash = ZipFile::fnvHash64(entryPath.data(), entryPath.size());
            info.contentKey = (static_cast<uint64_t>(crc32) << 32) | compressedSize;
            info.uncompressedSize = uncompressedSize;
            info.pathLen = static_cast<uint16_t>(entryPath.size());
            applyInfo(info);
          });
    }
  } else if (!cssFiles.empty()) {
    LOG_ERR("EBP", "Insufficient heap for CSS deduplication; parsing every stylesheet");
  }

  size_t skippedDuplicates = 0;
  CssParser::ParseResult parseResult = CssParser::ParseResult::Complete;

  // No cache yet - parse CSS files, inflating each straight into the
  // parser. The old path extracted every stylesheet to an SD temp file,
  // reopened and reread it, then deleted it: total CSS bytes crossed the
  // card three times (write + read + FAT churn) before first page.
  for (size_t cssIndex = 0; cssIndex < cssFiles.size(); cssIndex++) {
    // CSS is the long tail of first open on stylesheet-per-chapter books;
    // report 55-90% across the files and let the reader cancel between them.
    if (!progress.reportPercent(55 + static_cast<int>(35 * cssIndex / cssFiles.size()))) {
      LOG_DBG("EBP", "CSS parse cancelled at file %zu/%zu", cssIndex, cssFiles.size());
      cssParser->clear();
      return CssParser::ParseResult::Error;
    }
    const auto& cssPath = cssFiles[cssIndex];
    const uint64_t dedupKey = dedupEntries ? dedupEntries[cssIndex].contentKey : 0;
    if (dedupKey != 0) {
      const bool seen =
          std::any_of(dedupEntries.get(), dedupEntries.get() + cssIndex,
                      [dedupKey](const CssDedupEntry& candidate) { return candidate.contentKey == dedupKey; });
      if (seen) {
        skippedDuplicates++;
        continue;
      }
    }
    LOG_DBG("EBP", "Parsing CSS file: %s", cssPath.c_str());

    // Check heap before parsing - CSS parsing allocates heavily
    const uint32_t freeHeap = ESP.getFreeHeap();
    if (freeHeap < MIN_HEAP_FOR_CSS_PARSING) {
      LOG_ERR("EBP", "Insufficient heap for CSS parsing (%u bytes free, need %zu), skipping: %s", freeHeap,
              MIN_HEAP_FOR_CSS_PARSING, cssPath.c_str());
      if (parseResult == CssParser::ParseResult::Complete) {
        parseResult = CssParser::ParseResult::Partial;
      }
      continue;
    }

    // Size cap from the discovery enumeration; only a stylesheet discovery
    // never saw (path-format mismatch) pays a size lookup.
    size_t cssFileSize = 0;
    const bool sizeKnown = dedupEntries && dedupEntries[cssIndex].sizeKnown;
    if (sizeKnown) {
      cssFileSize = dedupEntries[cssIndex].uncompressedSize;
    } else {
      getItemSizeShared(cssPath, &cssFileSize, sharedZip);
    }
    if (cssFileSize > MAX_CSS_FILE_SIZE) {
      LOG_ERR("EBP", "CSS file too large (%zu bytes > %zu max), skipping: %s", cssFileSize, MAX_CSS_FILE_SIZE,
              cssPath.c_str());
      if (parseResult == CssParser::ParseResult::Complete) {
        parseResult = CssParser::ParseResult::Partial;
      }
      continue;
    }

    if (!cssParser->beginParseStream()) {
      parseResult = CssParser::ParseResult::Error;
      continue;
    }
    CssParseSink sink(*cssParser);
    if (!readItemToStreamShared(cssPath, sink, 4096, sharedZip)) {
      LOG_ERR("EBP", "Could not read CSS file: %s", cssPath.c_str());
      cssParser->endParseStream();
      parseResult = CssParser::ParseResult::Error;
      continue;
    }
    const CssParser::ParseResult streamResult = cssParser->endParseStream();
    if (streamResult == CssParser::ParseResult::Error) {
      parseResult = CssParser::ParseResult::Error;
    } else if (streamResult == CssParser::ParseResult::Partial && parseResult == CssParser::ParseResult::Complete) {
      parseResult = CssParser::ParseResult::Partial;
    }
  }

  if (parseResult == CssParser::ParseResult::Error) {
    LOG_ERR("EBP", "CSS parse failed; preserving any previous cache for a later retry");
    cssParser->clear();
    return parseResult;
  }

  if (parseResult == CssParser::ParseResult::Partial && cssParser->empty()) {
    LOG_ERR("EBP", "CSS parsing stopped before any usable rules were loaded; cache will not be replaced");
    cssParser->clear();
    return CssParser::ParseResult::Error;
  }

  if (parseResult == CssParser::ParseResult::Partial && hasPartialCache) {
    LOG_DBG("EBP", "CSS retry remained partial; preserving the previous partial cache");
    cssParser->clear();
    return parseResult;
  }

  // A partial cache remains useful for this session, but its header ensures a
  // later EPUB load retries the source stylesheets when more heap is available.
  if (!cssParser->saveToCache(parseResult == CssParser::ParseResult::Complete)) {
    LOG_ERR("EBP", "Failed to save CSS rules to cache");
    cssParser->clear();
    return CssParser::ParseResult::Error;
  }

  LOG_DBG("EBP", "Loaded %zu CSS style rules from %zu files (%zu identical duplicates skipped, %s)",
          cssParser->ruleCount(), cssFiles.size(), skippedDuplicates,
          parseResult == CssParser::ParseResult::Complete ? "complete" : "partial");
  cssParser->clear();
  return parseResult;
}

// load in the meta data for the epub file
// Opens the optional encrypted-entry accessor. A null result without an error
// means normal ZIP reads should be used. A hard error refuses the open with a
// user-presentable reason.
bool Epub::openProtection() {
  std::string err;
  decryptor = freeink::content::openProtectedBook(filepath, err);
  if (!err.empty()) {
    LOG_ERR("EBP", "protected content unavailable: %s", err.c_str());
    protectionError = err;
    return false;
  }
  if (decryptor) {
    LOG_DBG("EBP", "protected content; on-read access path open");
  }
  return true;
}

bool Epub::load(const bool buildIfMissing, const bool skipLoadingCss, EpubLoadProgress progress) {
  LOG_DBG("EBP", "Loading ePub: %s", filepath.c_str());

  if (!openProtection()) return false;
  loadCancelled_ = false;
  // One open archive for the whole build (plain ZIP only: encrypted
  // entries must go through the decryptor path). Every stage below used
  // to construct its own ZipFile -- open + EOCD scan + central-dir scan
  // per item, with the size-then-stream pattern scanning twice per file.
  auto sharedZipOwner = makeUniqueNoThrow<ZipFile>(filepath);
  ZipFile* sharedZip = nullptr;
  if (sharedZipOwner && !decryptor && !Txt::isTxtOrMd(filepath) && sharedZipOwner->open()) {
    sharedZip = sharedZipOwner.get();
  }
  const auto reportStage = [&](const int percent) {
    if (progress.reportPercent(percent)) return true;
    loadCancelled_ = true;
    LOG_DBG("EBP", "First-open indexing cancelled at %d%%", percent);
    return false;
  };

  // Initialize spine/TOC cache
  bookMetadataCache = makeUniqueNoThrow<BookMetadataCache>(cachePath);
  if (bookMetadataCache) bookMetadataCache->setSourcePath(filepath);
  // Always create CssParser - needed for inline style parsing even without CSS files
  cssParser = makeUniqueNoThrow<CssParser>(cachePath);
  if (!bookMetadataCache || !cssParser) {
    LOG_ERR("EBP", "OOM: EPUB metadata helpers");
    return false;
  }

  // Try to load existing cache first
  if (bookMetadataCache->load()) {
    if (Txt::isTxtOrMd(filepath)) {
      // Whole-book size (last cumulative), not spine 0's: a chapter-spine
      // TXT's first spine is only its first chapter.
      if (!Txt::validateCache(filepath, cachePath, getBookSize())) {
        LOG_DBG("EBP", "TXT/MD cache invalid or outdated: %s", filepath.c_str());
        if (!buildIfMissing) {
          return false;
        }
        bookMetadataCache = makeUniqueNoThrow<BookMetadataCache>(cachePath);
        if (bookMetadataCache) bookMetadataCache->setSourcePath(filepath);
        if (!bookMetadataCache) {
          LOG_ERR("EBP", "OOM: TXT/MD metadata cache");
          return false;
        }
        const bool built = Txt::buildTxtCache(filepath, cachePath, bookMetadataCache, progress);
        if (!built && !progress.reportPercent(0)) loadCancelled_ = true;
        return built;
      }
      LOG_DBG("EBP", "Loaded TXT/MD from cache: %s", filepath.c_str());
      return true;
    }
    if (!skipLoadingCss) {
      const CssParser::CacheStatus cacheStatus = cssParser->inspectCache();
      CssParser::CacheLoadResult cacheLoadResult = CssParser::CacheLoadResult::Invalid;
      if (cacheStatus == CssParser::CacheStatus::Complete) {
        cacheLoadResult = cssParser->loadFromCache();
      }

      if (cacheLoadResult == CssParser::CacheLoadResult::LowMemory) {
        LOG_ERR("EBP", "Insufficient heap to load CSS cache; keeping it for a later retry");
      } else if (cacheLoadResult != CssParser::CacheLoadResult::Complete) {
        LOG_DBG("EBP", "CSS cache missing, partial, or invalid; attempting to parse source stylesheets");
        if (cacheStatus == CssParser::CacheStatus::Invalid ||
            (cacheStatus == CssParser::CacheStatus::Complete &&
             cacheLoadResult == CssParser::CacheLoadResult::Invalid)) {
          cssParser->deleteCache();
        }

        BookMetadataCache::BookMetadata cachedMetadata = bookMetadataCache->coreMetadata;
        CssParser::ParseResult cssParseResult = CssParser::ParseResult::Error;
        if (!parseContentOpf(cachedMetadata, /*writeSpineEntries=*/false, /*metadataOnly=*/false, sharedZip)) {
          LOG_ERR("EBP", "Could not parse content.opf from cached bookMetadata for CSS files");
        } else {
          discoverCssFilesFromZip(sharedZip);
          bookMetadataCache.reset();
          cssParseResult = parseCssFiles(cacheStatus, sharedZip, progress);
          if (cssParseResult == CssParser::ParseResult::Error && !progress.reportPercent(90)) {
            loadCancelled_ = true;
            return false;  // book.bin stays valid; next open retries CSS only
          }
        }
        bookMetadataCache.reset();
        bookMetadataCache = makeUniqueNoThrow<BookMetadataCache>(cachePath);
        if (bookMetadataCache) bookMetadataCache->setSourcePath(filepath);
        if (!bookMetadataCache) {
          LOG_ERR("EBP", "OOM: BookMetadataCache (%u bytes)", static_cast<unsigned>(sizeof(BookMetadataCache)));
          return false;
        }
        if (!bookMetadataCache->load()) {
          LOG_ERR("EBP", "Failed to reload cache after CSS rebuild");
          return false;
        }
        const bool cssCacheChanged =
            cssParseResult == CssParser::ParseResult::Complete ||
            (cssParseResult == CssParser::ParseResult::Partial && cacheStatus != CssParser::CacheStatus::Partial);
        if (cssCacheChanged) {
          // The CSS cache changed, so section caches must use the same rule set.
          Storage.removeDir((cachePath + "/sections").c_str());
        }
      }
    }
    // Release the resolved CSS rule map: it is only needed transiently while building
    // section caches, and createSectionFile reloads it from cache on demand. Holding it
    // resident pins tens of KB for the whole reading session (more on warm resume into
    // an already-cached chapter, where createSectionFile never runs to clear it).
    cssParser->clear();
    cssEntryInfo.clear();
    cssEntryInfo.shrink_to_fit();
    LOG_DBG("EBP", "Loaded ePub: %s", filepath.c_str());
    return true;
  }

  // The book at this path is a different edition than the caches describe
  // (size/mtime stamp mismatch): sections, CSS, and cover thumbnails are
  // derived from the old file and must not survive into the rebuild.
  // Reading progress is kept — same path, plausibly the same book.
  if (bookMetadataCache->sourceChanged()) {
    Storage.removeDir((cachePath + "/sections").c_str());
    cssParser->deleteCache();
    // Collect first, delete after: removing entries mid-iteration can skip
    // the next dirent on FAT.
    std::vector<std::string> staleThumbs;
    if (auto dir = Storage.open(cachePath.c_str()); dir && dir.isDirectory()) {
      char name[128];
      for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
        entry.getName(name, sizeof(name));
        const bool isDir = entry.isDirectory();
        entry.close();
        if (!isDir && strncmp(name, "thumb_", 6) == 0 && staleThumbs.size() < 16) staleThumbs.emplace_back(name);
      }
      dir.close();
    }
    for (const auto& thumb : staleThumbs) Storage.remove((cachePath + "/" + thumb).c_str());
  }

  // If we didn't load from cache above and we aren't allowed to build, fail now
  if (!buildIfMissing) {
    return false;
  }

  if (Txt::isTxtOrMd(filepath)) {
    const bool built = Txt::buildTxtCache(filepath, cachePath, bookMetadataCache, progress);
    if (!built && !progress.reportPercent(0)) loadCancelled_ = true;
    return built;
  }

  // Cache doesn't exist or is invalid, build it
  LOG_DBG("EBP", "Cache not found, building spine/TOC cache");
  setupCacheDir();

  const uint32_t indexingStart = millis();

  // Begin building cache - stream entries to disk immediately
  if (!bookMetadataCache->beginWrite()) {
    LOG_ERR("EBP", "Could not begin writing cache");
    return false;
  }

  // OPF Pass
  const uint32_t opfStart = millis();
  BookMetadataCache::BookMetadata bookMetadata;
  if (!bookMetadataCache->beginContentOpfPass()) {
    LOG_ERR("EBP", "Could not begin writing content.opf pass");
    return false;
  }
  if (!reportStage(5)) return false;
  if (!parseContentOpf(bookMetadata, /*writeSpineEntries=*/true, /*metadataOnly=*/false, sharedZip)) {
    LOG_ERR("EBP", "Could not parse content.opf");
    return false;
  }
  discoverCssFilesFromZip(sharedZip);
  if (!reportStage(25)) return false;
  if (!bookMetadataCache->endContentOpfPass()) {
    LOG_ERR("EBP", "Could not end writing content.opf pass");
    return false;
  }
  LOG_DBG("EBP", "OPF pass completed in %lu ms", millis() - opfStart);

  // TOC Pass - try EPUB 3 nav first, fall back to NCX
  const uint32_t tocStart = millis();
  if (!bookMetadataCache->beginTocPass()) {
    LOG_ERR("EBP", "Could not begin writing toc pass");
    return false;
  }

  bool tocParsed = false;

  // Try EPUB 3 nav document first (preferred)
  if (!tocNavItem.empty()) {
    LOG_DBG("EBP", "Attempting to parse EPUB 3 nav document");
    const auto checkpoint = bookMetadataCache->tocCheckpoint();
    tocParsed = parseTocNavFile(sharedZip);
    const int navEntries = bookMetadataCache->getTocCount() - checkpoint.tocCount;
    const int navValid = bookMetadataCache->getValidTocCount() - checkpoint.validTocCount;
    // A nav that parses but yields nothing usable -- no entries at all, or
    // every href misses the spine -- is not a TOC: the contents list would
    // render rows that cannot be jumped to. Roll it back and let the NCX
    // (when the book has one) provide the real entries instead of appending
    // a second, duplicate list after the broken one. With no NCX the nav
    // entries are kept: a display-only list beats none.
    if ((!tocParsed || navEntries == 0 || navValid == 0) && !tocNcxItem.empty()) {
      LOG_DBG("EBP", "Nav TOC unusable (parsed=%d entries=%d valid=%d), falling back to NCX", tocParsed, navEntries,
              navValid);
      if (bookMetadataCache->rollbackToc(checkpoint)) {
        tocParsed = false;
      }
    }
  }

  // Fall back to NCX if nav parsing failed, wasn't available, or was unusable
  if (!tocParsed && !tocNcxItem.empty()) {
    LOG_DBG("EBP", "Falling back to NCX TOC");
    tocParsed = parseTocNcxFile(sharedZip);
  }

  if (!tocParsed) {
    LOG_ERR("EBP", "Warning: Could not parse any TOC format");
    // Continue anyway - book will work without TOC
  }

  if (!bookMetadataCache->endTocPass()) {
    LOG_ERR("EBP", "Could not end writing toc pass");
    return false;
  }
  LOG_DBG("EBP", "TOC pass completed in %lu ms", millis() - tocStart);

  // Close the cache files
  if (!bookMetadataCache->endWrite()) {
    LOG_ERR("EBP", "Could not end writing cache");
    return false;
  }

  // Build final book.bin
  const uint32_t buildStart = millis();
  if (!reportStage(45)) return false;
  if (!bookMetadataCache->buildBookBin(filepath, bookMetadata, sharedZip)) {
    LOG_ERR("EBP", "Could not update mappings and sizes");
    return false;
  }
  LOG_DBG("EBP", "buildBookBin completed in %lu ms", millis() - buildStart);
  LOG_DBG("EBP", "Total indexing completed in %lu ms", millis() - indexingStart);

  if (!bookMetadataCache->cleanupTmpFiles()) {
    LOG_DBG("EBP", "Could not cleanup tmp files - ignoring");
  }

  if (!skipLoadingCss) {
    // Parse CSS before reloading book.bin to leave more heap for CSS rule-table growth.
    bookMetadataCache.reset();
    const CssParser::ParseResult cssResult = parseCssFiles(cssParser->inspectCache(), sharedZip, progress);
    if (cssResult == CssParser::ParseResult::Error && !progress.reportPercent(90)) {
      // Cancelled during CSS: book.bin is already valid and the CSS cache
      // is simply missing, so the next open retries stylesheets only.
      loadCancelled_ = true;
      return false;
    }
    if (cssResult != CssParser::ParseResult::Error) {
      Storage.removeDir((cachePath + "/sections").c_str());
    }
  }

  // Reload the cache from disk so it's in the correct state
  bookMetadataCache = makeUniqueNoThrow<BookMetadataCache>(cachePath);
  if (bookMetadataCache) bookMetadataCache->setSourcePath(filepath);
  if (!bookMetadataCache) {
    LOG_ERR("EBP", "OOM: BookMetadataCache (%u bytes)", static_cast<unsigned>(sizeof(BookMetadataCache)));
    return false;
  }
  if (!bookMetadataCache->load()) {
    LOG_ERR("EBP", "Failed to reload cache after writing");
    return false;
  }

  cssEntryInfo.clear();
  cssEntryInfo.shrink_to_fit();
  progress.reportPercent(100);
  LOG_DBG("EBP", "Loaded ePub: %s", filepath.c_str());
  return true;
}

bool Epub::loadMetadata(std::string& title, std::string& author) {
  title.clear();
  author.clear();

  if (Txt::isTxtOrMd(filepath)) {
    title = utf8ComposeNfc(FsHelpers::getFileNameWithoutExtension(filepath));
    return true;
  }

  auto metadataCache = makeUniqueNoThrow<BookMetadataCache>(cachePath);
  if (metadataCache) metadataCache->setSourcePath(filepath);
  if (metadataCache && metadataCache->load()) {
    title = metadataCache->coreMetadata.title;
    author = metadataCache->coreMetadata.author;
    return true;
  }
  if (!metadataCache) {
    LOG_ERR("EBP", "Could not allocate metadata cache reader");
  }
  metadataCache.reset();

  ZipFile zip(filepath);
  if (!zip.open()) {
    LOG_DBG("EBP", "Could not open ePub for package metadata: %s", filepath.c_str());
    return false;
  }

  BookMetadataCache::BookMetadata metadata;
  const bool loaded = parseContentOpf(metadata, /*writeSpineEntries=*/false, /*metadataOnly=*/true, &zip);
  zip.close();
  if (!loaded) return false;

  title = std::move(metadata.title);
  author = std::move(metadata.author);
  return true;
}

bool Epub::clearCache() const {
  if (!Storage.exists(cachePath.c_str())) {
    LOG_DBG("EPB", "Cache does not exist, no action needed");
    return true;
  }

  if (!Storage.removeDir(cachePath.c_str())) {
    LOG_ERR("EPB", "Failed to clear cache");
    return false;
  }

  LOG_DBG("EPB", "Cache cleared successfully");
  return true;
}

void Epub::setupCacheDir() const {
  if (Storage.exists(cachePath.c_str())) {
    return;
  }

  Storage.mkdir(cachePath.c_str());
}

const std::string& Epub::getCachePath() const { return cachePath; }

const std::string& Epub::getPath() const { return filepath; }

const std::string& Epub::getTitle() const {
  static std::string blank;
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) return blank;
  return bookMetadataCache->coreMetadata.title;
}

const std::string& Epub::getAuthor() const {
  static std::string blank;
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) return blank;
  return bookMetadataCache->coreMetadata.author;
}

const std::string& Epub::getLanguage() const {
  static std::string blank;
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) return blank;
  return bookMetadataCache->coreMetadata.language;
}

std::string Epub::getCoverOverridePath() const { return cachePath + "/cover.override"; }

bool Epub::hasCoverOverride() const { return coverImageType(getCoverOverridePath()) != CoverImageType::None; }

std::string Epub::getCoverBmpPath(bool cropped, bool originalThresholds) const {
  const auto coverFileName =
      std::string("cover") + (originalThresholds ? "_original" : "_legacy_v2") + (cropped ? "_crop" : "");
  return cachePath + "/" + coverFileName + ".bmp";
}

std::string Epub::resolveCoverItemHref(bool* coverSearchComplete) {
  if (coverSearchComplete) *coverSearchComplete = true;
  if (Txt::isTxtOrMd(filepath)) {
    // Fresh lookup first: a companion image added (or swapped to another
    // extension) after the book was indexed must win over the cached href.
    std::string companionCover = Txt::findCompanionCoverImage(filepath);
    if (!companionCover.empty()) return companionCover;
    if (bookMetadataCache && bookMetadataCache->isLoaded()) return bookMetadataCache->coreMetadata.coverItemHref;
    return "";
  }
  if (bookMetadataCache && bookMetadataCache->isLoaded() &&
      !bookMetadataCache->coreMetadata.coverItemHref.empty()) {
    return bookMetadataCache->coreMetadata.coverItemHref;
  }
  // Empty cached href: re-read the OPF instead of trusting the cache, so
  // books indexed before the guide/first-spine fallback get another chance.
  if (!decryptor && !openProtection()) {
    if (coverSearchComplete) *coverSearchComplete = false;
    return "";
  }
  auto metadata = makeUniqueNoThrow<BookMetadataCache::BookMetadata>();
  if (!metadata) {
    LOG_ERR("EBP", "OOM: cover metadata");
    if (coverSearchComplete) *coverSearchComplete = false;
    return "";
  }
  if (!parseContentOpf(*metadata, /*writeSpineEntries=*/false, /*metadataOnly=*/false)) {
    if (coverSearchComplete) *coverSearchComplete = false;
    return "";
  }
  return metadata->coverItemHref;
}

bool Epub::generateCoverBmp(bool cropped, bool originalThresholds) {
  const std::string outputPath = getCoverBmpPath(cropped, originalThresholds);
  if (coverFileReady(outputPath)) return true;
  setupCacheDir();

  const std::string coverImageHref = resolveCoverItemHref();
  if (!coverImageHref.empty()) {
    const bool converted =
        Txt::isTxtOrMd(filepath)
            ? Txt::convertCoverImageToBmp(coverImageHref, outputPath, 0, cropped, originalThresholds)
            : convertExtractedCover(
                  *this, coverImageHref, outputPath, cropped ? "cropped cover" : "cover",
                  [cropped, originalThresholds](HalFile& source, HalFile& output) {
                    return JpegToBmpConverter::jpegFileToBmpStream(source, output, cropped, originalThresholds);
                  },
                  [cropped, originalThresholds](HalFile& source, HalFile& output) {
                    return PngToBmpConverter::pngFileToBmpStream(source, output, cropped, originalThresholds);
                  });
    if (converted) return true;
  }

  // No failure marker for the full cover: it is generated rarely (sleep /
  // carousel), and leaving no empty file keeps every attempt retryable.
  return convertOverrideCover(
      *this, outputPath, cropped ? "cropped cover" : "cover",
      [cropped, originalThresholds](HalFile& source, HalFile& output) {
        return JpegToBmpConverter::jpegFileToBmpStream(source, output, cropped, originalThresholds);
      },
      [cropped, originalThresholds](HalFile& source, HalFile& output) {
        return PngToBmpConverter::pngFileToBmpStream(source, output, cropped, originalThresholds);
      });
}

std::string Epub::getThumbBmpPath() const { return cachePath + "/thumb_[HEIGHT].bmp"; }
std::string Epub::getThumbBmpPath(int height) const { return cachePath + "/thumb_" + std::to_string(height) + ".bmp"; }

bool Epub::generateThumbBmp(int height) {
  if (coverFileReady(getThumbBmpPath(height))) return true;
  // A current-version failure marker skips the OPF re-read entirely; a new
  // override or companion image still bypasses it.
  if (coverFailureMarked(getThumbBmpPath(height)) && !hasCoverOverride() &&
      !(Txt::isTxtOrMd(filepath) && !Txt::findCompanionCoverImage(filepath).empty())) {
    return false;
  }
  setupCacheDir();
  bool coverSearchComplete = true;
  const std::string coverImageHref = resolveCoverItemHref(&coverSearchComplete);
  return generateThumbBmpForCover(height, coverImageHref, coverSearchComplete);
}

bool Epub::generateThumbBmpFromSource(int height) {
  if (coverFileReady(getThumbBmpPath(height))) return true;
  setupCacheDir();
  if (Txt::isTxtOrMd(filepath)) {
    // Same-name companion image (book.jpg/png/bmp beside book.txt/.md).
    // No companion and no override is not marked: adding the image later
    // must work without clearing the cache.
    std::string companionCover = Txt::findCompanionCoverImage(filepath);
    if (companionCover.empty() && !hasCoverOverride()) return false;
    return generateThumbBmpForCover(height, companionCover);
  }
  if (coverFailureMarked(getThumbBmpPath(height)) && !hasCoverOverride()) {
    return false;
  }
  // The cover of a protected book is encrypted like everything else; open
  // the accessor before parsing so guide/first-spine pages can be read.
  if (!decryptor && !openProtection()) {
    return generateThumbBmpForCover(height, "", /*coverSearchComplete=*/false);
  }
  // Parser input and metadata outlive parsing but exceed the small task stack budget.
  auto metadata = makeUniqueNoThrow<BookMetadataCache::BookMetadata>();
  auto zip = makeUniqueNoThrow<ZipFile>(filepath);
  if (!metadata || !zip) {
    LOG_ERR("EBP", "OOM: cover metadata");
    return generateThumbBmpForCover(height, "", /*coverSearchComplete=*/false);
  }
  // Encrypted entries must go through the decryptor, not the raw archive.
  ZipFile* sharedZip = nullptr;
  if (!decryptor) {
    if (!zip->open()) {
      LOG_ERR("EBP", "Could not open EPUB for cover metadata");
      return generateThumbBmpForCover(height, "", /*coverSearchComplete=*/false);
    }
    sharedZip = zip.get();
  }
  if (!parseContentOpf(*metadata, /*writeSpineEntries=*/false, /*metadataOnly=*/false, sharedZip)) {
    return generateThumbBmpForCover(height, "", /*coverSearchComplete=*/false);
  }
  zip.reset();
  return generateThumbBmpForCover(height, metadata->coverItemHref);
}

bool Epub::generateThumbBmpForCover(int height, const std::string& coverImageHref, bool coverSearchComplete) const {
  const int targetWidth = height * 3 / 5;
  const std::string outputPath = getThumbBmpPath(height);
  if (coverFileReady(outputPath)) {
    clearCoverFailureMarker(outputPath);
    return true;
  }
  const bool txtOrMd = Txt::isTxtOrMd(filepath);
  const bool failureMarked = coverFailureMarked(outputPath);

  // Internal/companion cover first, override as fallback. A marked failure
  // skips re-converting the same internal image but still tries a newly
  // appeared override; TXT/MD companion images are always retried because
  // the user can replace the file beside the book.
  if (!coverImageHref.empty() && (txtOrMd || !failureMarked)) {
    const bool converted =
        txtOrMd ? Txt::convertCoverImageToBmp(coverImageHref, outputPath, height)
                : convertExtractedCover(
                      *this, coverImageHref, outputPath, "thumbnail",
                      [targetWidth, height](HalFile& source, HalFile& output) {
                        return JpegToBmpConverter::jpegFileTo1BitBmpStreamWithSize(source, output, targetWidth,
                                                                                    height);
                      },
                      [targetWidth, height](HalFile& source, HalFile& output) {
                        return PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(source, output, targetWidth, height);
                      });
    if (converted) {
      clearCoverFailureMarker(outputPath);
      return true;
    }
  }

  if (convertOverrideCover(
          *this, outputPath, "thumbnail",
          [targetWidth, height](HalFile& source, HalFile& output) {
            return JpegToBmpConverter::jpegFileTo1BitBmpStreamWithSize(source, output, targetWidth, height);
          },
          [targetWidth, height](HalFile& source, HalFile& output) {
            return PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(source, output, targetWidth, height);
          })) {
    clearCoverFailureMarker(outputPath);
    return true;
  }

  if (coverImageHref.empty()) {
    LOG_DBG("EBP", "No known cover image for thumbnail");
  }
  // Mark only a completed, unsuccessful search of an EPUB's own cover.
  // Discovery failures and TXT/MD books stay retryable, and no empty
  // thumb file is left behind to be mistaken for a terminal marker.
  if (!txtOrMd && coverSearchComplete) writeCoverFailureMarker(outputPath, !coverImageHref.empty());
  Storage.remove(outputPath.c_str());
  return false;
}

uint8_t* Epub::readItemContentsToBytes(const std::string& itemHref, size_t* size, const bool trailingNullByte) const {
  if (itemHref.empty()) {
    LOG_DBG("EBP", "Failed to read item, empty href");
    return nullptr;
  }

  const std::string path = FsHelpers::normalisePath(itemHref);

  // Decode encrypted entries on demand in memory.
  if (decryptor && decryptor->isEncrypted(path)) {
    const size_t plainSize = decryptor->decryptedSize(path);
    if (plainSize > SIZE_MAX - (trailingNullByte ? 1 : 0)) return nullptr;
    const size_t total = plainSize + (trailingNullByte ? 1 : 0);
    uint8_t* content = static_cast<uint8_t*>(malloc(total > 0 ? total : 1));
    if (!content) {
      LOG_ERR("EBP", "insufficient memory for %s (%u bytes)", path.c_str(), static_cast<unsigned>(total));
      return nullptr;
    }
    struct BufferSink {
      uint8_t* data;
      size_t capacity;
      size_t written;
    } state{content, plainSize, 0};
    auto append = [](void* context, const uint8_t* data, size_t size) {
      auto* target = static_cast<BufferSink*>(context);
      if (size > target->capacity - target->written) return false;
      memcpy(target->data + target->written, data, size);
      target->written += size;
      return true;
    };
    if (!decryptor->decryptToSink(path, append, &state) || state.written != plainSize) {
      free(content);
      LOG_ERR("EBP", "content read failed for %s", path.c_str());
      return nullptr;
    }
    if (trailingNullByte) content[plainSize] = 0;
    if (size) *size = plainSize;
    return content;
  }

  const auto content = ZipFile(filepath).readFileToMemory(path.c_str(), size, trailingNullByte);
  if (!content) {
    LOG_DBG("EBP", "Failed to read item %s", path.c_str());
    return nullptr;
  }

  return content;
}

bool Epub::readItemContentsToStream(const std::string& itemHref, Print& out, const size_t chunkSize,
                                    const bool allowEarlyStop, const size_t psramChunkSize,
                                    CancelCheck cancellation) const {
  if (cancellation.isCancelled()) return false;
  if (itemHref.empty()) {
    LOG_DBG("EBP", "Failed to read item, empty href");
    return false;
  }

  if (Txt::isTxtOrMd(filepath)) {
    uint32_t rangeStart = 0;
    uint32_t rangeEnd = 0;
    if (Txt::parseSpineRange(itemHref, rangeStart, rangeEnd)) {
      return Txt::streamTxtRangeToHtml(filepath, out, cachePath, rangeStart, rangeEnd);
    }
    return Txt::streamTxtToHtml(filepath, out, cachePath);
  }

  const std::string path = FsHelpers::normalisePath(itemHref);

  if (decryptor && decryptor->isEncrypted(path)) {
    struct Sink {
      Print& out;
      CancelCheck cancellation;
    } sink{out, cancellation};
    auto append = [](void* context, const uint8_t* data, size_t size) {
      auto& sink = *static_cast<Sink*>(context);
      while (size) {
        if (sink.cancellation.isCancelled()) return false;
        const size_t chunk = std::min(size, size_t{16 * 1024});
        if (sink.out.write(data, chunk) != chunk) return false;
        data += chunk;
        size -= chunk;
      }
      return !sink.cancellation.isCancelled();
    };
    if (!decryptor->decryptToSink(path, append, &sink)) {
      LOG_ERR("EBP", "content read failed for %s", path.c_str());
      return false;
    }
    return true;
  }

  return ZipFile(filepath).readFileToStream(path.c_str(), out, chunkSize, allowEarlyStop, psramChunkSize, cancellation);
}

bool Epub::readItemToStreamShared(const std::string& itemHref, Print& out, const size_t chunkSize,
                                  ZipFile* sharedZip) const {
  // Encrypted entries and TXT sources keep their existing paths; the shared
  // archive only accelerates plain ZIP reads during the first-open build.
  if (!sharedZip || decryptor || Txt::isTxtOrMd(filepath)) {
    return readItemContentsToStream(itemHref, out, chunkSize);
  }
  if (itemHref.empty()) return false;
  const std::string path = FsHelpers::normalisePath(itemHref);
  return sharedZip->readFileToStream(path.c_str(), out, chunkSize);
}

bool Epub::getItemSizeShared(const std::string& itemHref, size_t* size, ZipFile* sharedZip) const {
  if (!sharedZip || decryptor || Txt::isTxtOrMd(filepath)) {
    return getItemSize(itemHref, size);
  }
  const std::string path = FsHelpers::normalisePath(itemHref);
  return sharedZip->getInflatedFileSize(path.c_str(), size);
}

bool Epub::extractItemToFile(const std::string& itemHref, const std::string& destPath, CancelCheck cancellation) const {
  if (cancellation.isCancelled()) return false;
  HalFile out;
  if (!Storage.openFileForWrite("EBP", destPath, out)) {
    return false;
  }
  // Large transfers are opt-in and PSRAM-only; ZIP falls back to the original 8 KiB buffers.
  const auto started = millis();
  const bool ok = readItemContentsToStream(itemHref, out, 8192, false, cancellation ? 16384 : 65536, cancellation) &&
                  !cancellation.isCancelled();
  LOG_DBG("EBP", "Image extraction: %lums", millis() - started);
  out.flush();
  out.close();
  if (!ok) {
    Storage.remove(destPath.c_str());
  }
  return ok;
}

bool Epub::getItemSize(const std::string& itemHref, size_t* size) const {
  if (Txt::isTxtOrMd(filepath)) {
    uint32_t rangeStart = 0;
    uint32_t rangeEnd = 0;
    if (Txt::parseSpineRange(itemHref, rangeStart, rangeEnd)) {
      if (size) *size = rangeEnd - rangeStart;
      return true;
    }
    HalFile f;
    if (Storage.openFileForRead("EBP", filepath, f)) {
      if (size) *size = f.size();
      return true;
    }
    return false;
  }
  const std::string path = FsHelpers::normalisePath(itemHref);
  return ZipFile(filepath).getInflatedFileSize(path.c_str(), size);
}

int Epub::getSpineItemsCount() const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    return 0;
  }
  return bookMetadataCache->getSpineCount();
}

size_t Epub::getCumulativeSpineItemSize(const int spineIndex) const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    return 0;
  }
  uint32_t cumulativeSize = 0;
  if (bookMetadataCache->getCumulativeSize(spineIndex, cumulativeSize)) return cumulativeSize;
  return getSpineItem(spineIndex).cumulativeSize;
}

BookMetadataCache::SpineEntry Epub::getSpineItem(const int spineIndex) const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    LOG_ERR("EBP", "getSpineItem called but cache not loaded");
    return {};
  }

  if (spineIndex < 0 || spineIndex >= bookMetadataCache->getSpineCount()) {
    LOG_ERR("EBP", "getSpineItem index:%d is out of range", spineIndex);
    return bookMetadataCache->getSpineEntry(0);
  }

  return bookMetadataCache->getSpineEntry(spineIndex);
}

BookMetadataCache::TocEntry Epub::getTocItem(const int tocIndex) const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    LOG_DBG("EBP", "getTocItem called but cache not loaded");
    return {};
  }

  if (tocIndex < 0 || tocIndex >= bookMetadataCache->getTocCount()) {
    LOG_DBG("EBP", "getTocItem index:%d is out of range", tocIndex);
    return {};
  }

  return bookMetadataCache->getTocEntry(tocIndex);
}

int Epub::getTocItemsCount() const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    return 0;
  }

  return bookMetadataCache->getTocCount();
}

// work out the section index for a toc index
int Epub::getSpineIndexForTocIndex(const int tocIndex) const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    LOG_ERR("EBP", "getSpineIndexForTocIndex called but cache not loaded");
    return 0;
  }

  if (tocIndex < 0 || tocIndex >= bookMetadataCache->getTocCount()) {
    LOG_ERR("EBP", "getSpineIndexForTocIndex: tocIndex %d out of range", tocIndex);
    return 0;
  }

  const int spineIndex = bookMetadataCache->getTocEntry(tocIndex).spineIndex;
  if (spineIndex < 0) {
    LOG_DBG("EBP", "Section not found for TOC index %d", tocIndex);
    return 0;
  }

  return spineIndex;
}

int Epub::getTocIndexForSpineIndex(const int spineIndex) const { return getSpineItem(spineIndex).tocIndex; }

size_t Epub::getBookSize() const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded() || bookMetadataCache->getSpineCount() == 0) {
    return 0;
  }
  return getCumulativeSpineItemSize(getSpineItemsCount() - 1);
}

int Epub::getSpineIndexForTextReference() const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) {
    LOG_ERR("EBP", "getSpineIndexForTextReference called but cache not loaded");
    return 0;
  }
  LOG_DBG("EBP", "Core Metadata: cover(%d)=%s, textReference(%d)=%s",
          bookMetadataCache->coreMetadata.coverItemHref.size(), bookMetadataCache->coreMetadata.coverItemHref.c_str(),
          bookMetadataCache->coreMetadata.textReferenceHref.size(),
          bookMetadataCache->coreMetadata.textReferenceHref.c_str());

  if (bookMetadataCache->coreMetadata.textReferenceHref.empty()) {
    // there was no textReference in epub, so we return 0 (the first chapter)
    return 0;
  }

  // loop through spine items to get the correct index matching the text href
  for (size_t i = 0; i < getSpineItemsCount(); i++) {
    if (getSpineItem(i).href == bookMetadataCache->coreMetadata.textReferenceHref) {
      LOG_DBG("EBP", "Text reference %s found at index %d", bookMetadataCache->coreMetadata.textReferenceHref.c_str(),
              i);
      return i;
    }
  }
  // This should not happen, as we checked for empty textReferenceHref earlier
  LOG_DBG("EBP", "Section not found for text reference");
  return 0;
}

// Calculate progress in book (returns 0.0-1.0)
float Epub::calculateProgress(const int currentSpineIndex, const float currentSpineRead) const {
  const size_t bookSize = getBookSize();
  if (bookSize == 0) {
    return 0.0f;
  }
  const size_t prevChapterSize = (currentSpineIndex >= 1) ? getCumulativeSpineItemSize(currentSpineIndex - 1) : 0;
  const size_t curChapterSize = getCumulativeSpineItemSize(currentSpineIndex) - prevChapterSize;
  const float sectionProgSize = currentSpineRead * static_cast<float>(curChapterSize);
  const float totalProgress = static_cast<float>(prevChapterSize) + sectionProgSize;
  return totalProgress / static_cast<float>(bookSize);
}

int Epub::resolveHrefToSpineIndex(const std::string& href) const {
  if (!bookMetadataCache || !bookMetadataCache->isLoaded()) return -1;

  // Split before decoding so escaped '#' characters in filenames stay part of the path.
  const size_t hashPos = href.find('#');
  const std::string rawTarget = hashPos != std::string::npos ? href.substr(0, hashPos) : href;
  const std::string target = FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(rawTarget));

  // Same-file reference (anchor-only)
  if (target.empty()) return -1;

  // Exact, then unique case-insensitive path, then unique file name
  // (TocHref.h). The old first-file-name-match returned the wrong chapter
  // when two spine files shared a name in different folders.
  toc_href::HrefMatcher matcher(target);
  for (int i = 0; i < getSpineItemsCount(); i++) {
    matcher.consider(i, FsHelpers::normalisePath(getSpineItem(i).href));
  }
  return matcher.result();
}
