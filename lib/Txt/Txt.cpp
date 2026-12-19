#include "Txt.h"

#include <BufferedFile.h>
#include <FsHelpers.h>
#include <JpegToBmpConverter.h>
#include <Logging.h>
#include <Memory.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>

namespace {
constexpr uint32_t CHAPTER_INDEX_MAGIC = 0x43545854;  // "TXTC"
// SamOS stage 4: Big5/UTF-16/GB18030 detection changes what a cached
// index may contain, so SamOS builds use fresh version numbers.
// SamOS v1.2: header gains the source mtime (16 -> 20 bytes) so a same-size
// replacement at the same path rebuilds the chapter index; versions bumped
// again in every lineage.
// SamOS v2.6: bumped again (9 -> 10) together with the txt-cache-version
// marker and the HTML TXT_CACHE_VERSION tag. v2.5 bumped only this index
// version, but the book.bin TOC is gated by that marker/tag pair, so a book
// whose TOC was built by older detection (title-only chapter list) kept
// serving the stale TOC and never rebuilt. All three must move together
// whenever chapter detection changes.
// SamOS v2.5: chapter detection now accepts full-width indentation/spacing
// (U+3000 etc.), full-width digits, formal numerals and bracket-wrapped
// headings. A chapters.bin cached by older detection (typically count=0
// for a "　　第一章" book) otherwise validates forever and the chapter
// list stays empty, so the TXT version bumps in every lineage to force
// one rebuild. Markdown detection is unchanged; its versions stay.
#ifdef SAMOS_PRODUCT
constexpr uint8_t CHAPTER_INDEX_VERSION = 10;
constexpr uint8_t CHAPTER_INDEX_VERSION_MARKDOWN = 6;
#else
constexpr uint8_t CHAPTER_INDEX_VERSION = 10;
constexpr uint8_t CHAPTER_INDEX_VERSION_MARKDOWN = 8;
#endif
constexpr size_t INDEX_YIELD_BYTES = 64 * 1024;

struct ChapterIndexHeader {
  uint32_t magic = CHAPTER_INDEX_MAGIC;
  uint32_t fileSize = 0;
  uint32_t count = 0;
  uint32_t sourceMtime = 0;  // 0 = filesystem gave none; size-only check then
  uint16_t recordSize = sizeof(txt_chapter_index::Record);
  uint8_t version = CHAPTER_INDEX_VERSION;
  txt_encoding::Encoding encoding = txt_encoding::Encoding::Unknown;
};
static_assert(sizeof(ChapterIndexHeader) == 20);

bool encodingMatches(const txt_encoding::Encoding expected, const txt_encoding::Encoding cached) {
  return expected == txt_encoding::Encoding::Unknown || cached == txt_encoding::Encoding::Unknown || expected == cached;
}

txt_encoding::Encoding detectEncoding(HalFile& source, uint8_t* buffer, const size_t capacity, const size_t fileSize) {
  // The first chunk decides BOM and UTF-16 (NUL parity) cases, including
  // files whose opening is pure ASCII. Only when it is inconclusive do we
  // scan for the first non-ASCII byte and sample from there, as before.
  const size_t firstSize = std::min(capacity, fileSize);
  if (firstSize > 0 && source.seek(0) && source.read(buffer, firstSize) == static_cast<int>(firstSize)) {
    const auto first = txt_encoding::detect(buffer, firstSize, firstSize == fileSize);
    if (first != txt_encoding::Encoding::Unknown) return first;
    if (firstSize == fileSize) return first;
  }
  size_t sourceOffset = 0;
  while (sourceOffset < fileSize) {
    const size_t chunkSize = std::min(capacity, fileSize - sourceOffset);
    if (!source.seek(sourceOffset)) break;
    const int bytesRead = source.read(buffer, chunkSize);
    if (bytesRead <= 0) break;
    for (int i = 0; i < bytesRead; ++i) {
      if (buffer[i] < 0x80) continue;
      const size_t nonAsciiOffset = sourceOffset + static_cast<size_t>(i);
      const size_t sampleSize = std::min(capacity, fileSize - nonAsciiOffset);
      if (!source.seek(nonAsciiOffset) || source.read(buffer, sampleSize) != static_cast<int>(sampleSize)) {
        return txt_encoding::Encoding::Utf8;
      }
      return txt_encoding::detect(buffer, sampleSize, nonAsciiOffset + sampleSize == fileSize);
    }
    sourceOffset += static_cast<size_t>(bytesRead);
  }
  return txt_encoding::Encoding::Unknown;
}
}  // namespace

Txt::Txt(std::string path, std::string cacheBasePath)
    : filepath(std::move(path)), cacheBasePath(std::move(cacheBasePath)) {
  // Generate cache path from file path hash
  const size_t hash = std::hash<std::string>{}(filepath);
  cachePath = this->cacheBasePath + "/txt_" + std::to_string(hash);
}

bool Txt::load() {
  if (loaded) {
    return true;
  }

  if (!Storage.exists(filepath.c_str())) {
    LOG_ERR("TXT", "Missing: %s", filepath.c_str());
    return false;
  }

  HalFile file;
  if (!Storage.openFileForRead("TXT", filepath, file)) {
    LOG_ERR("TXT", "Open failed: %s", filepath.c_str());
    return false;
  }

  const uint64_t sourceSize = file.fileSize64();
  if (sourceSize >= UINT32_MAX) {
    LOG_ERR("TXT", "Source >=4GiB: %s", filepath.c_str());
    return false;
  }
  fileSize = static_cast<size_t>(sourceSize);
  sourceMtime = file.modificationTime();

  loaded = true;
  LOG_DBG("TXT", "Loaded %s (%zu B)", filepath.c_str(), fileSize);
  return true;
}

std::string Txt::getTitle() const {
  // Extract filename without path and extension
  size_t lastSlash = filepath.find_last_of('/');
  std::string filename = (lastSlash != std::string::npos) ? filepath.substr(lastSlash + 1) : filepath;

  // Remove .txt extension
  if (FsHelpers::hasTxtExtension(filename)) {
    filename.resize(filename.length() - 4);
  }

  return filename;
}

void Txt::setupCacheDir() const {
  if (!Storage.exists(cacheBasePath.c_str())) {
    Storage.mkdir(cacheBasePath.c_str());
  }
  if (!Storage.exists(cachePath.c_str())) {
    Storage.mkdir(cachePath.c_str());
  }
}

std::string Txt::findCoverImage() const {
  // Get the folder containing the txt file
  size_t lastSlash = filepath.find_last_of('/');
  std::string folder = (lastSlash != std::string::npos) ? filepath.substr(0, lastSlash) : "";
  if (folder.empty()) {
    folder = "/";
  }

  // Get the base filename without extension (e.g., "mybook" from "/books/mybook.txt")
  std::string baseName = getTitle();

  // Image extensions to try
  const char* extensions[] = {".bmp", ".jpg", ".jpeg", ".png", ".BMP", ".JPG", ".JPEG", ".PNG"};

  // First priority: look for image with same name as txt file (e.g., mybook.jpg)
  for (const auto& ext : extensions) {
    std::string coverPath = folder + "/" + baseName + ext;
    if (Storage.exists(coverPath.c_str())) {
      LOG_DBG("TXT", "Cover: %s", coverPath.c_str());
      return coverPath;
    }
  }

  // Fallback: look for cover image files
  const char* coverNames[] = {"cover", "Cover", "COVER"};
  for (const auto& name : coverNames) {
    for (const auto& ext : extensions) {
      std::string coverPath = folder + "/" + std::string(name) + ext;
      if (Storage.exists(coverPath.c_str())) {
        LOG_DBG("TXT", "Fallback cover: %s", coverPath.c_str());
        return coverPath;
      }
    }
  }

  return "";
}

std::string Txt::getCoverBmpPath() const { return cachePath + "/cover.bmp"; }

bool Txt::generateCoverBmp() const {
  // Already generated, return true
  if (Storage.exists(getCoverBmpPath().c_str())) {
    return true;
  }

  std::string coverImagePath = findCoverImage();
  if (coverImagePath.empty()) {
    LOG_DBG("TXT", "No cover");
    return false;
  }

  // Setup cache directory
  setupCacheDir();

  if (FsHelpers::hasBmpExtension(coverImagePath)) {
    // Copy BMP file to cache
    LOG_DBG("TXT", "Copy BMP cover");
    HalFile src, dst;
    if (!Storage.openFileForRead("TXT", coverImagePath, src)) {
      return false;
    }
    if (!Storage.openFileForWrite("TXT", getCoverBmpPath(), dst)) {
      return false;
    }
    uint8_t buffer[1024];
    while (src.available()) {
      size_t bytesRead = src.read(buffer, sizeof(buffer));
      dst.write(buffer, bytesRead);
    }
    LOG_DBG("TXT", "BMP copied");
    return true;
  } else if (FsHelpers::hasJpgExtension(coverImagePath)) {
    // Convert JPG/JPEG to BMP (same approach as Epub)
    LOG_DBG("TXT", "Convert JPG cover");
    HalFile coverJpg, coverBmp;
    if (!Storage.openFileForRead("TXT", coverImagePath, coverJpg)) {
      return false;
    }
    if (!Storage.openFileForWrite("TXT", getCoverBmpPath(), coverBmp)) {
      return false;
    }
    const bool success = JpegToBmpConverter::jpegFileToBmpStream(coverJpg, coverBmp);

    if (!success) {
      LOG_ERR("TXT", "JPG conversion failed");
      Storage.remove(getCoverBmpPath().c_str());
    } else {
      LOG_DBG("TXT", "JPG converted");
    }
    return success;
  }

  // PNG files are not supported (would need a PNG decoder)
  LOG_ERR("TXT", "Cover requires BMP/JPG/JPEG");
  return false;
}

bool Txt::clearCache() const {
  if (!Storage.exists(cachePath.c_str())) {
    LOG_DBG("TXT", "No cache");
    return true;
  }

  if (!Storage.removeDir(cachePath.c_str())) {
    LOG_ERR("TXT", "Cache clear failed");
    return false;
  }

  LOG_DBG("TXT", "Cache cleared");
  return true;
}

bool Txt::readContent(uint8_t* buffer, size_t offset, size_t length) const {
  if (!loaded) {
    return false;
  }

  HalFile file;
  if (!Storage.openFileForRead("TXT", filepath, file)) {
    return false;
  }

  if (!file.seek(offset)) {
    return false;
  }

  size_t bytesRead = file.read(buffer, length);
  return bytesRead > 0;
}

bool Txt::openChapterIndex(HalFile& file, txt_encoding::Encoding& encoding, uint32_t& count) const {
#ifdef SAMOS_LEGACY_PRODUCT
  const bool markdown = FsHelpers::hasMarkdownExtension(filepath);
#else
  constexpr bool markdown = false;
#endif
  count = 0;
  const std::string path = cachePath + "/chapters.bin";
  if (!Storage.openFileForRead("TXT", path, file)) return false;

  ChapterIndexHeader header;
  if (file.read(&header, sizeof(header)) != static_cast<int>(sizeof(header)) || header.magic != CHAPTER_INDEX_MAGIC ||
      header.version != (markdown ? CHAPTER_INDEX_VERSION_MARKDOWN : CHAPTER_INDEX_VERSION) ||
      header.recordSize != sizeof(txt_chapter_index::Record) || header.fileSize != fileSize ||
      (header.sourceMtime != 0 && sourceMtime != 0 && header.sourceMtime != sourceMtime) ||
      !txt_encoding::isSerializedValueValid(static_cast<uint8_t>(header.encoding)) ||
      !txt_encoding::isSupported(header.encoding) || !encodingMatches(encoding, header.encoding) ||
      header.count > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
    return false;
  }

  const uint64_t expectedSize =
      sizeof(header) + static_cast<uint64_t>(header.count) * sizeof(txt_chapter_index::Record);
  if (file.fileSize64() != expectedSize) return false;

  // Validate sequentially in blocks: the old loop seek+read every 196 B
  // record (a chapter-rich book paid thousands of SD transactions on
  // every open, and streamTxtToHtml paid it again). One 16-record block
  // buffer, transient; OOM degrades to one record at a time, still
  // sequential. The handle is left rewound to the first record.
  constexpr uint32_t kBlockRecords = 16;
  auto block = makeUniqueNoThrow<txt_chapter_index::Record[]>(kBlockRecords);
  const uint32_t blockCapacity = block ? kBlockRecords : 1;
  txt_chapter_index::Record single;
  uint32_t previousOffset = 0;
  for (uint32_t base = 0; base < header.count; base += blockCapacity) {
    const uint32_t chunk = std::min(blockCapacity, header.count - base);
    txt_chapter_index::Record* records = block ? block.get() : &single;
    if (file.read(records, chunk * sizeof(txt_chapter_index::Record)) !=
        static_cast<int>(chunk * sizeof(txt_chapter_index::Record))) {
      return false;
    }
    for (uint32_t j = 0; j < chunk; ++j) {
      const uint32_t i = base + j;
      const auto& chapter = records[j];
      if (chapter.sourceOffset >= fileSize || memchr(chapter.title, '\0', sizeof(chapter.title)) == nullptr ||
          (i > 0 && chapter.sourceOffset <= previousOffset)) {
        return false;
      }
      uint8_t level;
      if ((markdown ? txt_chapter_index::markdownTitle(chapter.title, level)
                    : txt_chapter_index::chapterTitle(chapter.title))
              .empty()) {
        return false;
      }
      previousOffset = chapter.sourceOffset;
    }
  }
  if (!file.seek(sizeof(header))) return false;
  if (encoding == txt_encoding::Encoding::Unknown) encoding = header.encoding;
  count = header.count;
  return true;
}

bool Txt::buildChapterIndex(txt_encoding::Encoding& encoding, uint8_t* scratch, const size_t scratchSize,
                            uint32_t& count, LoadProgress progress) const {
  count = 0;
  if (!loaded || !scratch || scratchSize < 1024 || fileSize > std::numeric_limits<uint32_t>::max()) return false;

  setupCacheDir();
  const std::string finalPath = cachePath + "/chapters.bin";
  const std::string tempPath = finalPath + ".tmp";
  const std::string backupPath = finalPath + ".bak";
  if (Storage.exists(tempPath.c_str())) Storage.remove(tempPath.c_str());

  HalFile source;
  if (!Storage.openFileForRead("TXT", filepath, source)) return false;

  // The line buffer only ever holds a candidate title: TXT lines cap at
  // TITLE_CAPACITY source bytes (transcode expansion fits in 1 KiB);
  // Markdown heading detection keeps its historical 4 KiB line window.
  // Everything else in the scratch is read chunk -- with the caller's
  // 16 KiB workspace that is a ~15 KiB (TXT) / ~12 KiB (MD) SD read
  // instead of the old fixed 4 KiB.
#ifdef SAMOS_LEGACY_PRODUCT
  const bool markdownFile = FsHelpers::hasMarkdownExtension(filepath);
#else
  constexpr bool markdownFile = false;
#endif
  const size_t lineCapacity = std::min(scratchSize / 2, markdownFile ? size_t{4096} : size_t{1024});
  const size_t readCapacity = scratchSize - lineCapacity;
  uint8_t* const lineBuffer = scratch + readCapacity;
  if (encoding == txt_encoding::Encoding::Unknown) {
    encoding = detectEncoding(source, scratch, readCapacity, fileSize);
    if (!source.seek(0)) return false;
  }
  if (!txt_encoding::isSupported(encoding)) return false;

  ChapterIndexHeader header;
#ifdef SAMOS_LEGACY_PRODUCT
  const bool markdown = FsHelpers::hasMarkdownExtension(filepath);
#else
  constexpr bool markdown = false;
#endif
  header.version = markdown ? CHAPTER_INDEX_VERSION_MARKDOWN : CHAPTER_INDEX_VERSION;
  txt_chapter_index::MarkdownHeadings headings;
  header.fileSize = static_cast<uint32_t>(fileSize);
  header.sourceMtime = sourceMtime;
  header.encoding = encoding;

  bool writeOk = false;
  bool cancelled = false;
  {
    HalFile output;
    if (!Storage.openFileForWrite("TXT", tempPath, output)) {
      return false;
    }
    // Chapter records are 196 B writes interleaved with multi-KiB source
    // reads; unbuffered, each evicts SdFat's shared sector cache. Buffer
    // 4 KiB (degrades to passthrough on OOM) and patch the header after
    // the final flush.
    serialization::BufferedFileWriter buffered(output, 4096);
    buffered.write(&header, sizeof(header));

    size_t lineLength = 0;
    size_t lineStartOffset = 0;
    size_t sourceOffset = 0;
    bool lineTooLong = false;

    const auto appendChapter = [&]() {
      if (lineLength == 0 || lineTooLong) return true;

      size_t utf8Length = lineLength;
      if (encoding != txt_encoding::Encoding::Utf8 && encoding != txt_encoding::Encoding::Unknown) {
        const auto converted = txt_encoding::transcodeInPlace(encoding, lineBuffer, lineLength, lineCapacity, true);
        if (converted.rawLength == 0 || converted.utf8Length == 0) return true;
        utf8Length = converted.utf8Length;
      } else {
        lineBuffer[utf8Length] = '\0';
      }

      const auto line = std::string_view(reinterpret_cast<const char*>(lineBuffer), utf8Length);
      // Keep the raw ATX prefix in the fixed record; metadata derives its level.
      if (markdown && !headings.accept(line)) return true;
      const auto title = markdown ? line : txt_chapter_index::chapterTitle(line);
      if (title.size() >= txt_chapter_index::TITLE_CAPACITY) return true;
      if (title.empty()) return true;

      txt_chapter_index::Record chapter;
      chapter.sourceOffset = static_cast<uint32_t>(lineStartOffset);
      memcpy(chapter.title, title.data(), title.size());
      chapter.title[title.size()] = '\0';
      if (header.count >= static_cast<uint32_t>(std::numeric_limits<int>::max())) {
        return false;
      }
      buffered.write(&chapter, sizeof(chapter));
      ++header.count;
      return true;
    };

    const bool utf16 = encoding == txt_encoding::Encoding::Utf16Le || encoding == txt_encoding::Encoding::Utf16Be;
    // UTF-16LE: the 00 half of the LF unit (0A 00) arrives after the newline
    // byte; it must be skipped or it prefixes (and misaligns) the next line.
    bool skipUtf16LeLfTail = false;
    while (sourceOffset < fileSize) {
      const size_t chunkSize = std::min(readCapacity, fileSize - sourceOffset);
      const int bytesRead = source.read(scratch, chunkSize);
      if (bytesRead <= 0) break;
      if (!utf16) {
        // Fast path: memchr per line segment instead of a per-byte loop
        // over the whole book. Only the first capLimit-1 bytes of a line
        // are ever kept (candidate title); the rest just marks it long.
        const size_t capLimit = markdown ? lineCapacity : txt_chapter_index::TITLE_CAPACITY;
        size_t pos = 0;
        const size_t total = static_cast<size_t>(bytesRead);
        while (pos < total) {
          const void* hit = memchr(scratch + pos, '\n', total - pos);
          const size_t segmentEnd = hit ? static_cast<size_t>(static_cast<const uint8_t*>(hit) - scratch) : total;
          if (!lineTooLong && segmentEnd > pos) {
            const size_t room = lineLength + 1 < capLimit ? capLimit - 1 - lineLength : 0;
            const size_t take = std::min(room, segmentEnd - pos);
            memcpy(lineBuffer + lineLength, scratch + pos, take);
            lineLength += take;
            if (take < segmentEnd - pos) lineTooLong = true;
          }
          if (!hit) break;
          if (!appendChapter()) return false;
          lineLength = 0;
          lineTooLong = false;
          lineStartOffset = sourceOffset + segmentEnd + 1;
          pos = segmentEnd + 1;
        }
      } else {
        for (int i = 0; i < bytesRead; ++i) {
          const uint8_t value = scratch[i];
          const size_t absolute = sourceOffset + static_cast<size_t>(i);
          if (skipUtf16LeLfTail) {
            skipUtf16LeLfTail = false;
            continue;
          }
          // In UTF-16 a 0x0A byte can be half of a CJK character; only the
          // correctly aligned unit (0A 00 LE / 00 0A BE) ends a line.
          const bool newline = value == '\n' && (encoding == txt_encoding::Encoding::Utf16Le
                                                     ? (absolute % 2 == 0)
                                                     : (absolute % 2 == 1));
          if (newline) {
            if (encoding == txt_encoding::Encoding::Utf16Be && !lineTooLong && lineLength > 0 &&
                lineBuffer[lineLength - 1] == 0) {
              // The 00 half of the BE LF unit (00 0A) was already buffered as
              // the line's last byte; left in, it transcodes as a truncated
              // unit -> trailing U+FFFD on every chapter title.
              --lineLength;
            }
            if (!appendChapter()) return false;
            lineLength = 0;
            lineTooLong = false;
            skipUtf16LeLfTail = encoding == txt_encoding::Encoding::Utf16Le;
            lineStartOffset = absolute + (encoding == txt_encoding::Encoding::Utf16Le ? 2 : 1);
          } else if (!lineTooLong) {
            if (lineLength + 1 < (markdown ? lineCapacity : txt_chapter_index::TITLE_CAPACITY)) {
              lineBuffer[lineLength++] = value;
            } else {
              lineTooLong = true;
            }
          }
        }
      }
      sourceOffset += static_cast<size_t>(bytesRead);
      if (sourceOffset % INDEX_YIELD_BYTES < static_cast<size_t>(bytesRead)) {
        vTaskDelay(1);
        // Chapter scan is 10-70% of TXT first open; report by bytes so a
        // multi-MB book shows movement and can be cancelled mid-scan.
        const int percent =
            fileSize ? 10 + static_cast<int>(60 * static_cast<uint64_t>(sourceOffset) / fileSize) : 70;
        if (!progress.reportPercent(percent)) {
          cancelled = true;
          break;
        }
      }
    }

    if (cancelled) {
      // Fall through to tmp cleanup below; no chapters.bin is promoted.
    } else if (sourceOffset != fileSize || !appendChapter() || !buffered.flush() || !output.seek(0) ||
               output.write(&header, sizeof(header)) != sizeof(header)) {
      return false;
    } else {
      output.flush();
      writeOk = true;
    }
  }

  if (cancelled) {
    Storage.remove(tempPath.c_str());
    return false;
  }
  if (!writeOk) return false;
  if (Storage.exists(backupPath.c_str())) {
    if (Storage.exists(finalPath.c_str())) {
      Storage.remove(backupPath.c_str());
    } else if (!Storage.rename(backupPath.c_str(), finalPath.c_str())) {
      return false;
    }
  }
  const bool hadFinal = Storage.exists(finalPath.c_str());
  if (hadFinal && !Storage.rename(finalPath.c_str(), backupPath.c_str())) return false;
  if (!Storage.rename(tempPath.c_str(), finalPath.c_str())) {
    if (hadFinal) Storage.rename(backupPath.c_str(), finalPath.c_str());
    Storage.remove(tempPath.c_str());
    return false;
  }
  if (hadFinal) Storage.remove(backupPath.c_str());
  count = header.count;
  LOG_DBG("TXT", "Built TXT chapter index: %u entries", static_cast<unsigned>(count));
  return true;
}

bool Txt::readChapter(HalFile& file, const uint32_t count, const uint32_t index,
                      txt_chapter_index::Record& chapter) const {
  if (index >= count) return false;
  const uint64_t position = sizeof(ChapterIndexHeader) + static_cast<uint64_t>(index) * sizeof(chapter);
  if (position > std::numeric_limits<size_t>::max() || !file.seek(static_cast<size_t>(position)) ||
      file.read(&chapter, sizeof(chapter)) != static_cast<int>(sizeof(chapter)) || chapter.sourceOffset >= fileSize ||
      memchr(chapter.title, '\0', sizeof(chapter.title)) == nullptr) {
    return false;
  }
  return true;
}

bool Txt::seekFirstChapter(HalFile& file) const { return file.seek(sizeof(ChapterIndexHeader)); }

bool Txt::readNextChapter(HalFile& file, txt_chapter_index::Record& chapter) const {
  return file.read(&chapter, sizeof(chapter)) == static_cast<int>(sizeof(chapter)) &&
         chapter.sourceOffset < fileSize && memchr(chapter.title, '\0', sizeof(chapter.title)) != nullptr;
}

bool Txt::findChapterForOffset(HalFile& file, const uint32_t count, const uint32_t sourceOffset,
                               uint32_t& chapterIndex) const {
  if (count == 0) return false;
  uint32_t first = 0;
  uint32_t last = count;
  while (first < last) {
    const uint32_t middle = first + (last - first) / 2;
    txt_chapter_index::Record chapter;
    if (!readChapter(file, count, middle, chapter)) return false;
    if (chapter.sourceOffset <= sourceOffset) {
      first = middle + 1;
    } else {
      last = middle;
    }
  }
  chapterIndex = first == 0 ? 0 : first - 1;
  return true;
}

int Txt::tocIndexForPosition(const std::string& filepath, const std::string& epubCachePath,
                             const uint32_t visibleOffset, uint8_t* chapterProgress) {
  Txt txt(filepath, "/.crosspoint");
  HalFile mapping, chapters;
  uint32_t sourceOffset = 0, count = 0, chapterIndex = 0;
  txt_encoding::Encoding encoding = txt_encoding::Encoding::Unknown;
  if (!txt.load() || !Storage.openFileForRead("TXT", epubCachePath + "/txt-map.bin", mapping) ||
      !txt_progress::sourceForVisible(mapping, txt.getFileSize(), visibleOffset, sourceOffset) ||
      !txt.openChapterIndex(chapters, encoding, count))
    return -1;
  const auto progressWithin = [&](uint32_t begin, uint32_t end) {
    if (chapterProgress)
      *chapterProgress =
          end > begin
              ? static_cast<uint8_t>(std::min<uint64_t>(100, uint64_t(sourceOffset - begin) * 100 / (end - begin)))
              : 0;
  };
  if (!count) {
    progressWithin(0, txt.getFileSize());
    return 0;
  }
  txt_chapter_index::Record first;
  if (!txt.readChapter(chapters, count, 0, first)) return -1;
  if (sourceOffset < first.sourceOffset) {
    progressWithin(0, first.sourceOffset);
    return 0;
  }  // Preface precedes the first named chapter.
  if (!txt.findChapterForOffset(chapters, count, sourceOffset, chapterIndex)) return -1;
  if (chapterProgress) {
    if (!txt.readChapter(chapters, count, chapterIndex, first)) return -1;
    const uint32_t begin = first.sourceOffset;
    uint32_t end = txt.getFileSize();
    if (chapterIndex + 1 < count) {
      if (!txt.readChapter(chapters, count, chapterIndex + 1, first) || first.sourceOffset <= begin) return -1;
      end = first.sourceOffset;
    }
    progressWithin(begin, end);
  }
  // The converted TOC starts with the book title, followed by disk-indexed chapters.
  return static_cast<int>(chapterIndex + 1);
}
