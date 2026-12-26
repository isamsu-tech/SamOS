#include <BufferedFile.h>
#include <Epub/BookMetadataCache.h>
#include <FsHelpers.h>
#include <JpegToBmpConverter.h>
#include <Logging.h>
#include <Memory.h>
#include <PngToBmpConverter.h>
#include <Utf8.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <optional>

#include "Txt.h"
#include "TxtProgress.h"
#include "TxtToHtml.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include "MarkdownFormatter.h"
#endif

namespace {
bool openChapters(Txt& txt, HalFile& chapters, txt_encoding::Encoding& encoding, uint32_t& count,
                  LoadProgress progress = {}) {
  if (!txt.load()) return false;
  if (txt.openChapterIndex(chapters, encoding, count)) return true;
  chapters.close();  // The invalid index must close before replacement/reopen.
  // One indexing workspace, released before allocating conversion buffers.
  // 16 KiB halves the SD read count of the whole-book chapter scan vs the
  // old 8 KiB; fall back rather than fail on a fragmented heap.
  auto scratch = makeUniqueNoThrow<uint8_t[]>(16384);
  size_t scratchSize = 16384;
  if (!scratch) {
    scratch = makeUniqueNoThrow<uint8_t[]>(8192);
    scratchSize = 8192;
  }
  if (!scratch) {
    LOG_ERR("TXT", "OOM: chapter-index workspace (8192 bytes)");
    return false;
  }
  return txt.buildChapterIndex(encoding, scratch.get(), scratchSize, count, progress) &&
         txt.openChapterIndex(chapters, encoding, count);
}

struct ConversionIndex {
  Txt& txt;
  HalFile& chapters;
  serialization::BufferedFileWriter& mapping;
  txt_progress::Header header;
  txt_chapter_index::Record chapter;
  uint32_t chapterCount = 0;
  uint32_t nextChapter = 0;
  uint8_t lastWidth = 255;
  uint8_t lastStep = 255;

  bool advance() {
    if (nextChapter == chapterCount) {
      chapter.sourceOffset = UINT32_MAX;
      return true;
    }
    return txt.readChapter(chapters, chapterCount, nextChapter++, chapter);
  }
};
}  // namespace

namespace {
// SamOS v3.6 chapter-spine plan. A spine is one detected chapter (plus a
// preface spine before the first chapter); a chapter larger than
// kMaxSpineBytes -- or a book with no detected chapters at all -- is cut
// into chunks at line boundaries so no single spine conversion/layout can
// again cost minutes on a 10 MB book. Chunk continuations carry no TOC
// entry; buildBookBin inherits the previous spine's tocIndex for them.
constexpr uint32_t kMaxSpineBytes = 384 * 1024;
constexpr uint32_t kChunkTargetBytes = 256 * 1024;
constexpr uint32_t kChunkSearchBytes = 128 * 1024;

struct SpineRange {
  uint32_t start = 0;
  uint32_t end = 0;
  int32_t chapterIndex = -1;  // -1 = preface / no-chapter book
  bool firstOfChapter = false;
  const char* title = "";  // valid only during the callback
};

// First line boundary at or after `target`, searching at most
// kChunkSearchBytes; returns rangeEnd when none is found (the caller then
// emits the rest unchunked rather than splitting a character/paragraph).
uint32_t findChunkEnd(HalFile& source, const uint32_t target, const uint32_t rangeEnd,
                      const txt_encoding::Encoding encoding) {
  const bool utf16 = encoding == txt_encoding::Encoding::Utf16Le || encoding == txt_encoding::Encoding::Utf16Be;
  uint32_t pos = utf16 ? (target & ~1u) : target;
  if (pos >= rangeEnd || !source.seek(pos)) return rangeEnd;
  uint8_t buffer[4096];
  const uint32_t limit = std::min(rangeEnd, target + kChunkSearchBytes);
  while (pos < limit) {
    const size_t want = std::min<size_t>(sizeof(buffer), limit - pos);
    const int got = source.read(buffer, want);
    if (got <= 0) return rangeEnd;
    for (int i = 0; i < got; ++i) {
      if (utf16) {
        // Newline is a 2-byte unit; chapter offsets are unit-aligned, and
        // pos started aligned, so only even positions can start one.
        if (((pos + static_cast<uint32_t>(i)) & 1u) != 0 || i + 1 >= got) continue;
        const bool newline = encoding == txt_encoding::Encoding::Utf16Le
                                 ? (buffer[i] == '\n' && buffer[i + 1] == 0)
                                 : (buffer[i] == 0 && buffer[i + 1] == '\n');
        if (newline) return pos + static_cast<uint32_t>(i) + 2;
      } else if (buffer[i] == '\n') {
        // 0x0A never appears inside a UTF-8/GBK/Big5 multibyte sequence
        // (trail bytes are >= 0x40), so a byte scan is character-safe.
        return pos + static_cast<uint32_t>(i) + 1;
      }
    }
    pos += static_cast<uint32_t>(got);
  }
  return rangeEnd;
}

// Walk the spine plan in order. The callback returns false to stop early
// (migration search); that is not an error. Returns false only on an
// index/source read failure. No plan is materialised in RAM: chapters are
// re-read sequentially from chapters.bin on each walk.
template <typename Callback>
bool forEachSpineRange(Txt& txt, HalFile& chapters, const uint32_t chapterCount,
                       const txt_encoding::Encoding encoding, Callback&& callback) {
  const uint32_t fileSize = static_cast<uint32_t>(txt.getFileSize());
  HalFile source;
  bool sourceOpen = false;
  const auto emit = [&](uint32_t start, const uint32_t end, const int32_t chapterIndex, const char* title) {
    bool first = true;
    while (end - start > kMaxSpineBytes) {
      if (!sourceOpen) {
        sourceOpen = Storage.openFileForRead("TXT", txt.getPath(), source);
        if (!sourceOpen) break;
      }
      const uint32_t chunkEnd = findChunkEnd(source, start + kChunkTargetBytes, end, encoding);
      if (chunkEnd <= start || chunkEnd >= end) break;
      if (!callback(SpineRange{start, chunkEnd, chapterIndex, first, title})) return false;
      first = false;
      start = chunkEnd;
    }
    return callback(SpineRange{start, end, chapterIndex, first, title});
  };

  uint32_t segmentStart = 0;
  int32_t segmentChapter = -1;
  char segmentTitle[txt_chapter_index::TITLE_CAPACITY] = {};
  for (uint32_t i = 0; i <= chapterCount; ++i) {
    uint32_t segmentEnd = fileSize;
    txt_chapter_index::Record next;
    if (i < chapterCount) {
      if (!txt.readChapter(chapters, chapterCount, i, next)) return false;
      segmentEnd = next.sourceOffset;
    }
    if (segmentEnd > segmentStart) {
      if (!emit(segmentStart, segmentEnd, segmentChapter, segmentTitle)) return true;  // stopped by callback
    }
    if (i < chapterCount) {
      segmentStart = segmentEnd;
      segmentChapter = static_cast<int32_t>(i);
      memcpy(segmentTitle, next.title, sizeof(segmentTitle));
    }
  }
  return true;
}

std::string spineHref(const uint32_t start, const uint32_t end) {
  char href[40];
  snprintf(href, sizeof(href), "txt/%u-%u.html", static_cast<unsigned>(start), static_cast<unsigned>(end));
  return href;
}
}  // namespace

bool Txt::parseSpineRange(std::string_view href, uint32_t& start, uint32_t& end) {
  if (href.size() < 12 || href.substr(0, 4) != "txt/" || href.substr(href.size() - 5) != ".html") return false;
  const std::string_view body = href.substr(4, href.size() - 9);
  const size_t dash = body.find('-');
  if (dash == std::string_view::npos || dash == 0 || dash + 1 >= body.size()) return false;
  uint64_t values[2] = {0, 0};
  const std::string_view parts[2] = {body.substr(0, dash), body.substr(dash + 1)};
  for (int p = 0; p < 2; ++p) {
    for (const char c : parts[p]) {
      if (c < '0' || c > '9') return false;
      values[p] = values[p] * 10 + static_cast<unsigned>(c - '0');
      if (values[p] > UINT32_MAX) return false;
    }
  }
  if (values[1] <= values[0]) return false;
  start = static_cast<uint32_t>(values[0]);
  end = static_cast<uint32_t>(values[1]);
  return true;
}

bool Txt::isTxtOrMd(std::string_view path) {
  return FsHelpers::hasTxtExtension(path) || FsHelpers::hasMarkdownExtension(path);
}

std::string Txt::findCompanionCoverImage(const std::string& filepath) {
  std::string folder = FsHelpers::extractFolderPath(filepath);

  std::string baseName = FsHelpers::getFileNameWithoutExtension(filepath);
  const char* extensions[] = {".bmp", ".jpg", ".jpeg", ".png", ".BMP", ".JPG", ".JPEG", ".PNG"};

  for (const auto& ext : extensions) {
    std::string coverPath = folder + "/" + baseName + ext;
    if (Storage.exists(coverPath.c_str())) return coverPath;
  }

  const char* coverNames[] = {"cover", "Cover", "COVER"};
  for (const auto& name : coverNames) {
    for (const auto& ext : extensions) {
      std::string coverPath = folder + "/" + std::string(name) + ext;
      if (Storage.exists(coverPath.c_str())) return coverPath;
    }
  }

  return "";
}

bool Txt::convertCoverImageToBmp(const std::string& imagePath, const std::string& destBmpPath, int thumbHeight,
                                 bool cropped, bool originalThresholds) {
  if (!Storage.exists(imagePath.c_str())) return false;

  const bool isBmp = FsHelpers::hasBmpExtension(imagePath);
  const bool isJpg = FsHelpers::hasJpgExtension(imagePath);
  const bool isPng = FsHelpers::hasPngExtension(imagePath);
  if (!isBmp && !isJpg && !isPng) return false;

  HalFile src, dst;
  if (!Storage.openFileForRead("TXT", imagePath, src) || !Storage.openFileForWrite("TXT", destBmpPath, dst)) {
    return false;
  }

  bool success = false;
  if (isBmp) {
    uint8_t buf[128];
    int n;
    success = true;
    while ((n = src.read(buf, sizeof(buf))) > 0) {
      if (dst.write(buf, n) != static_cast<size_t>(n)) {
        success = false;
        break;
      }
    }
    if (n < 0) {
      success = false;
    }
  } else if (thumbHeight > 0) {
    const int targetWidth = thumbHeight * 0.6;
    const int targetHeight = thumbHeight;
    if (isJpg) {
      success = JpegToBmpConverter::jpegFileTo1BitBmpStreamWithSize(src, dst, targetWidth, targetHeight);
    } else if (isPng) {
      success = PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(src, dst, targetWidth, targetHeight);
    }
  } else {
    if (isJpg) {
      success = JpegToBmpConverter::jpegFileToBmpStream(src, dst, cropped, originalThresholds);
    } else if (isPng) {
      success = PngToBmpConverter::pngFileToBmpStream(src, dst, cropped, originalThresholds);
    }
  }

  src.close();
  dst.close();

  if (!success) {
    Storage.remove(destBmpPath.c_str());
  }

  return success;
}

bool Txt::streamTxtToHtml(const std::string& filepath, Print& out, const std::string& cachePath) {
  Txt txt(filepath, "/.crosspoint");
  HalFile source, chapters;
  txt_encoding::Encoding encoding = txt_encoding::Encoding::Unknown;
  uint32_t chapterCount = 0;
  if (!openChapters(txt, chapters, encoding, chapterCount) || txt.getFileSize() >= UINT32_MAX ||
      !Storage.openFileForRead("TXT", filepath, source))
    return false;
  const std::string mapPath = cachePath + "/txt-map.bin";
  const std::string temporary = mapPath + ".tmp";
  bool converted = false;
  {
    HalFile mapping;
    if (!Storage.openFileForWrite("TXT", temporary, mapping)) return false;
    // Map records are 12 B and fire on every width/step change (nearly
    // every punctuation mark in CJK text), interleaved with 8 KiB HTML
    // writes: unbuffered, each one is an SD sector-cache eviction.
    // Buffer 4 KiB; header patch happens after flush below.
    serialization::BufferedFileWriter bufferedMapping(mapping, 4096);
    ConversionIndex index{txt, chapters, bufferedMapping};
    index.chapterCount = chapterCount;
    index.header.sourceSize = static_cast<uint32_t>(txt.getFileSize());
    index.header.encoding = static_cast<uint8_t>(encoding);
    if (!index.advance()) return false;
    bufferedMapping.write(&index.header, sizeof(index.header));
    TxtToHtml::Options options;
    options.encoding = encoding;
    options.context = &index;
    options.chapterOffset = [](void* context) { return static_cast<ConversionIndex*>(context)->chapter.sourceOffset; };
    options.nextChapter = [](void* context) { return static_cast<ConversionIndex*>(context)->advance(); };
    options.map = [](void* context, const uint32_t source, const uint32_t visible, const uint8_t width,
                     const uint8_t step) {
      auto& index = *static_cast<ConversionIndex*>(context);
      if (width == index.lastWidth && step == index.lastStep) return true;
      // Run-length records keep long ASCII/GBK spans compact; alternating widths remain disk-backed.
      if (index.mapping.position() > UINT32_MAX - sizeof(txt_progress::Record)) return false;
      const txt_progress::Record record{source, visible, width, step};
      index.mapping.write(&record, sizeof(record));
      ++index.header.count;
      index.lastWidth = width;
      index.lastStep = step;
      return true;
    };
    converted = TxtToHtml::stream(
        filepath, &source,
        [](void* ctx, uint8_t* buf, size_t size) { return static_cast<HalFile*>(ctx)->read(buf, size); }, out, options);
    if (converted) {
      converted = bufferedMapping.flush() && mapping.seek(0) &&
                  mapping.write(&index.header, sizeof(index.header)) == sizeof(index.header);
      mapping.flush();
    }
  }
  if (!converted || !Storage.replaceFile(temporary.c_str(), mapPath.c_str())) {
    Storage.remove(temporary.c_str());
    return false;
  }
  return true;
}

bool Txt::streamTxtRangeToHtml(const std::string& filepath, Print& out, const std::string& cachePath,
                               const uint32_t start, const uint32_t end) {
  Txt txt(filepath, "/.crosspoint");
  HalFile source, chapters;
  txt_encoding::Encoding encoding = txt_encoding::Encoding::Unknown;
  uint32_t chapterCount = 0;
  // openChapters validates chapters.bin (built by buildTxtCache before any
  // spine exists) and yields the encoding; the range itself needs no
  // chapter records -- it is exactly one chapter/chunk.
  if (!openChapters(txt, chapters, encoding, chapterCount) || end > txt.getFileSize() || start >= end ||
      !Storage.openFileForRead("TXT", filepath, source) || !source.seek(start)) {
    return false;
  }
  struct RangeReader {
    HalFile* file;
    uint32_t remaining;
  } reader{&source, end - start};
  // One anchor at the range start (the chapter heading, or a chunk
  // continuation): the parser's chapter-boundary page break is a no-op on
  // the still-empty first page, and no later chapter starts inside a range.
  struct AnchorState {
    uint32_t offset;
  } anchor{start};
  TxtToHtml::Options options;
  options.encoding = encoding;
  options.sourceStart = start;
  options.context = &anchor;
  options.chapterOffset = [](void* context) { return static_cast<AnchorState*>(context)->offset; };
  options.nextChapter = [](void* context) {
    static_cast<AnchorState*>(context)->offset = UINT32_MAX;
    return true;
  };
  // No options.map: visible offsets in a chapter spine are spine-local, and
  // a range conversion must not clobber the whole-book txt-map a pre-v3.6
  // cache may still carry (progress migration reads it in buildTxtCache).
  (void)cachePath;
  return TxtToHtml::stream(
      filepath, &reader,
      [](void* ctx, uint8_t* buf, size_t size) {
        auto& range = *static_cast<RangeReader*>(ctx);
        if (range.remaining == 0) return 0;
        const size_t want = std::min<size_t>(size, range.remaining);
        const int got = range.file->read(buf, want);
        if (got > 0) range.remaining -= static_cast<uint32_t>(got);
        return got;
      },
      out, options);
}

namespace {
bool resolveSourcePosition(const std::string& filepath, const std::string& cachePath, uint32_t sourceOffset,
                           uint32_t& visibleOffset) {
  Txt txt(filepath, "/.crosspoint");
  if (!txt.load() || txt.getFileSize() >= UINT32_MAX || sourceOffset > txt.getFileSize()) return false;
  const std::string mapPath = cachePath + "/txt-map.bin";
  const std::string htmlPath = cachePath + "/html/0.html";
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (Storage.exists(htmlPath.c_str())) {
      HalFile mapping;
      if (Storage.openFileForRead("TXT", mapPath, mapping) &&
          txt_progress::resolve(mapping, txt.getFileSize(), sourceOffset, visibleOffset))
        return true;
    }
    if (attempt) break;
    if (!Storage.ensureDirectoryExists((cachePath + "/html").c_str())) break;
    const std::string temporary = htmlPath + ".tmp";
    bool converted = false;
    {
      HalFile output;
      if (!Storage.openFileForWrite("TXT", temporary, output)) break;
      converted = Txt::streamTxtToHtml(filepath, output, cachePath);
      output.flush();
    }
    if (!converted || !Storage.replaceFile(temporary.c_str(), htmlPath.c_str())) {
      Storage.remove(temporary.c_str());
      break;
    }
  }
  return false;
}
}  // namespace

bool Txt::resolveChapterPosition(const std::string& filepath, const std::string& cachePath, std::string_view anchor,
                                 uint32_t& visibleOffset) {
  if (anchor.size() <= 4 || anchor.substr(0, 4) != "txt-") return false;
  uint64_t sourceOffset = 0;
  for (char c : anchor.substr(4)) {
    if (c < '0' || c > '9') return false;
    sourceOffset = sourceOffset * 10 + static_cast<unsigned>(c - '0');
    if (sourceOffset > UINT32_MAX) return false;
  }
  return resolveSourcePosition(filepath, cachePath, static_cast<uint32_t>(sourceOffset), visibleOffset);
}

txt_progress::LegacyResult Txt::restoreLegacyProgress(const std::string& filepath, const std::string& cachePath,
                                                      uint32_t& visibleOffset) {
  Txt txt(filepath, "/.crosspoint");
  if (!txt.load() || txt.getFileSize() >= UINT32_MAX) return txt_progress::LegacyResult::Failed;
  uint32_t sourceOffset = 0;
  const auto legacy = txt_progress::readLegacySource(txt.getCachePath().c_str(), txt.getFileSize(), sourceOffset);
  if (legacy != txt_progress::LegacyResult::Restored) return legacy;
  if (resolveSourcePosition(filepath, cachePath, sourceOffset, visibleOffset)) return legacy;
  LOG_ERR("TXT", "Resume failed; keeping old progress: %s", filepath.c_str());
  return txt_progress::LegacyResult::Failed;
}

txt_progress::LegacyResult Txt::restoreMarkdownProgress(const std::string& filepath, const std::string& cachePath,
                                                        uint32_t& visibleOffset) {
  if (!FsHelpers::hasMarkdownExtension(filepath)) return txt_progress::LegacyResult::Absent;
  Txt txt(filepath, "/.crosspoint");
  if (!txt.load() || txt.getFileSize() >= UINT32_MAX) return txt_progress::LegacyResult::Failed;
  uint32_t source = 0;
  const auto result = txt_progress::readReflowSource(cachePath.c_str(), txt.getFileSize(), source);
  if (result != txt_progress::LegacyResult::Restored) return result;
  return resolveSourcePosition(filepath, cachePath, source, visibleOffset) ? result
                                                                           : txt_progress::LegacyResult::Failed;
}

void Txt::invalidateCache(const std::string& cachePath) {
  Storage.removeDir((cachePath + "/html").c_str());
  Storage.removeDir((cachePath + "/sections").c_str());
}

bool Txt::validateCache(const std::string& filepath, const std::string& cachePath, size_t cachedSize) {
  char metadataVersion[4] = {};
  const std::string marker = cachePath + "/txt-cache-version";
  bool valid = Storage.readFileToBuffer(marker.c_str(), metadataVersion, sizeof(metadataVersion)) == 1 &&
               metadataVersion[0] ==
#ifdef SAMOS_PRODUCT
                   // '5': chapter-spine TXT layout (v3.6); older markers
                   // rebuild once and migrate progress in buildTxtCache.
                   (FsHelpers::hasMarkdownExtension(filepath) ? '6' : '5');
#elif defined(SAMOS_LEGACY_PRODUCT)
                   (FsHelpers::hasMarkdownExtension(filepath) ? '5' : '2');
#else
                   '2';
#endif

  // 1. If html/0.html exists, check its embedded version comment
  const std::string htmlPath = cachePath + "/html/0.html";
  if (Storage.exists(htmlPath.c_str())) {
    HalFile htmlFile;
    if (Storage.openFileForRead("TXT", htmlPath, htmlFile)) {
      char header[80] = {0};
      const int bytesRead = htmlFile.read(header, sizeof(header) - 1);
      if (bytesRead > 0) {
        header[bytesRead] = '\0';
        if (strstr(header, TxtToHtml::cacheVersionTag(filepath)) == nullptr) {
          LOG_DBG("TXT", "Stale HTML cache: %s", htmlPath.c_str());
          valid = false;
        }
      } else {
        valid = false;
      }
    } else {
      valid = false;
    }
  }

  // 2. Check if source file size changed
  if (valid && cachedSize > 0) {
    HalFile rawFile;
    if (Storage.openFileForRead("TXT", filepath, rawFile)) {
      if (rawFile.fileSize64() != cachedSize) {
        LOG_DBG("TXT", "File size changed: %u != %u", static_cast<uint32_t>(rawFile.size()),
                static_cast<uint32_t>(cachedSize));
        valid = false;
      }
    } else {
      valid = false;
    }
  }

  if (!valid) {
    LOG_DBG("TXT", "Rebuild HTML/sections: %s", filepath.c_str());
    invalidateCache(cachePath);
  }

  return valid;
}

namespace {
// SamOS v3.6: build the chapter-spine metadata for a .txt book. The old
// single-spine layout converted and laid out the whole book before the
// first page could show (and again, as a prefix, for every far chapter /
// percent jump); stock firmware instead indexes chapters once and lays
// out only the target chapter. This mirrors that: chapters.bin (already
// disk-backed) becomes the spine list, each spine href encodes its source
// range, and cumulative sizes are the range lengths, so percent jumps
// resolve to a spine by table lookup and build only that chapter.
bool buildChapterSpineTxtCache(const std::string& filepath, const std::string& cachePath,
                               std::unique_ptr<BookMetadataCache>& bookMetadataCache, LoadProgress progress) {
  if (!Storage.exists(cachePath.c_str())) Storage.mkdir(cachePath.c_str());
  Txt txt(filepath, "/.crosspoint");
  HalFile chapters;
  txt_encoding::Encoding encoding = txt_encoding::Encoding::Unknown;
  uint32_t chapterCount = 0;
  if (!progress.reportPercent(10)) return false;
  // Whole-book chapter scan, once per book (cached in chapters.bin after):
  // the only remaining O(book) step, and it is a line scan, not layout.
  if (!openChapters(txt, chapters, encoding, chapterCount, progress)) return false;
  if (chapterCount > 20000) {
    // Spine/TOC indexes are int16 in book.bin; a book with this many
    // detected headings is a detection false-positive storm, not chapters.
    LOG_ERR("TXT", "Too many TXT chapters (%u); refusing chapter-spine layout", static_cast<unsigned>(chapterCount));
    return false;
  }
  const uint32_t fileSize = static_cast<uint32_t>(txt.getFileSize());
  if (!progress.reportPercent(75)) return false;

  // Migrate pre-v3.6 progress (spine 0, whole-book visible offset) to
  // (chapter spine, spine-local visible offset) BEFORE the old html/map
  // caches are invalidated. The old txt-map converts visible<->source
  // exactly; without it, fall back to the saved page ratio for the source
  // position and a byte-density estimate inside the chapter, which lands
  // in the right chapter rather than losing the place entirely.
  std::optional<std::array<uint8_t, 10>> migratedProgress;
  {
    char marker[4] = {};
    const bool oldLayout = Storage.readFileToBuffer((cachePath + "/txt-cache-version").c_str(), marker,
                                                    sizeof(marker)) != 1 ||
                           marker[0] != '5';
    HalFile progressFile;
    if (oldLayout && Storage.openFileForRead("TXT", cachePath + "/progress.bin", progressFile)) {
      const uint64_t progressSize = progressFile.fileSize64();
      std::optional<uint32_t> sourceOffset;
      std::optional<uint32_t> globalVisible;
      if (progressSize == 10) {
        uint8_t data[10];
        if (progressFile.read(data, sizeof(data)) == static_cast<int>(sizeof(data))) {
          const uint16_t oldSpine = data[0] | (data[1] << 8);
          const uint16_t oldPage = data[2] | (data[3] << 8);
          const uint16_t oldTotal = data[4] | (data[5] << 8);
          const uint32_t visible = static_cast<uint32_t>(data[6]) | (static_cast<uint32_t>(data[7]) << 8) |
                                   (static_cast<uint32_t>(data[8]) << 16) | (static_cast<uint32_t>(data[9]) << 24);
          if (oldSpine == 0 && (visible > 0 || oldPage > 0)) {
            globalVisible = visible;
            HalFile mapping;
            uint32_t source = 0;
            if (visible > 0 && Storage.openFileForRead("TXT", cachePath + "/txt-map.bin", mapping) &&
                txt_progress::sourceForVisible(mapping, fileSize, visible, source)) {
              sourceOffset = source;
            } else if (oldTotal > 0 && oldPage != UINT16_MAX) {
              sourceOffset = static_cast<uint32_t>(static_cast<uint64_t>(fileSize) *
                                                   std::min<uint16_t>(oldPage, oldTotal) / oldTotal);
            }
          }
        }
      } else if (progressSize == 8 || progressSize == 4) {
        uint32_t source = 0;
        if (txt_progress::readLegacySource(cachePath.c_str(), fileSize, source) ==
            txt_progress::LegacyResult::Restored) {
          sourceOffset = source;
        }
      }
      progressFile.close();
      if (sourceOffset && *sourceOffset > 0) {
        int spineIndex = 0;
        bool found = false;
        uint32_t rangeStart = 0;
        const bool walked = forEachSpineRange(txt, chapters, chapterCount, encoding, [&](const SpineRange& range) {
          if (*sourceOffset >= range.start && *sourceOffset < range.end) {
            found = true;
            rangeStart = range.start;
            return false;
          }
          ++spineIndex;
          return true;
        });
        if (walked && found) {
          uint32_t localVisible = (*sourceOffset - rangeStart) / 2;
          HalFile mapping;
          uint32_t visibleAtSource = 0;
          uint32_t visibleAtRangeStart = 0;
          if (Storage.openFileForRead("TXT", cachePath + "/txt-map.bin", mapping) &&
              txt_progress::resolve(mapping, fileSize, *sourceOffset, visibleAtSource) &&
              txt_progress::resolve(mapping, fileSize, rangeStart, visibleAtRangeStart) &&
              visibleAtSource >= visibleAtRangeStart) {
            // +1: the chapter spine's parser counts its body newline, so
            // the range's first character is local visible offset 1.
            localVisible = visibleAtSource - visibleAtRangeStart + 1;
          } else if (globalVisible && *globalVisible > 0 && rangeStart == 0) {
            localVisible = *globalVisible;
          }
          std::array<uint8_t, 10> data{};
          data[0] = static_cast<uint8_t>(spineIndex);
          data[1] = static_cast<uint8_t>(spineIndex >> 8);
          // Page/total are chapter-local now and unknown until layout; the
          // visible offset is the exact coordinate the reader restores by.
          data[6] = static_cast<uint8_t>(localVisible);
          data[7] = static_cast<uint8_t>(localVisible >> 8);
          data[8] = static_cast<uint8_t>(localVisible >> 16);
          data[9] = static_cast<uint8_t>(localVisible >> 24);
          migratedProgress = data;
          LOG_DBG("TXT", "Migrating TXT progress to chapter spine %d local offset %u", spineIndex,
                  static_cast<unsigned>(localVisible));
        }
      }
    }
  }

  // Derived whole-book caches go; chapters.bin and progress.bin stay.
  Txt::invalidateCache(cachePath);
  Storage.remove((cachePath + "/txt-map.bin").c_str());
  Storage.remove((cachePath + "/txt-map.bin.tmp").c_str());

  if (!bookMetadataCache->beginWrite() || !bookMetadataCache->beginContentOpfPass()) return false;
  int spineCount = 0;
  std::string firstHref;
  bool planOk = forEachSpineRange(txt, chapters, chapterCount, encoding, [&](const SpineRange& range) {
    const std::string href = spineHref(range.start, range.end);
    if (firstHref.empty()) firstHref = href;
    bookMetadataCache->createSpineEntry(href);
    ++spineCount;
    return spineCount <= 30000;
  });
  if (!planOk || spineCount == 0 || spineCount > 30000 || !bookMetadataCache->endContentOpfPass()) return false;

  if (!bookMetadataCache->beginTocPass()) return false;
  const std::string title = FsHelpers::getFileNameWithoutExtension(filepath);
  bookMetadataCache->createTocEntry(title, firstHref, "", 0);
  planOk = forEachSpineRange(txt, chapters, chapterCount, encoding, [&](const SpineRange& range) {
    if (range.chapterIndex >= 0 && range.firstOfChapter) {
      // No anchor: the chapter IS the spine, so selection lands at its
      // first page with no prefix layout and no offset resolution.
      bookMetadataCache->createTocEntry(range.title, spineHref(range.start, range.end), "", 0);
    }
    return true;
  });
  if (!planOk || !bookMetadataCache->endTocPass() || !bookMetadataCache->endWrite()) return false;

  BookMetadataCache::BookMetadata bookMetadata;
  bookMetadata.title = utf8ComposeNfc(title);
  bookMetadata.language = "en";
  const std::string companionCover = Txt::findCompanionCoverImage(filepath);
  if (!companionCover.empty()) bookMetadata.coverItemHref = companionCover;
  if (!progress.reportPercent(90)) return false;
  if (!bookMetadataCache->buildBookBin(filepath, bookMetadata)) return false;
  bookMetadataCache->cleanupTmpFiles();
  bookMetadataCache = makeUniqueNoThrow<BookMetadataCache>(cachePath);
  if (bookMetadataCache) bookMetadataCache->setSourcePath(filepath);
  if (!bookMetadataCache || !bookMetadataCache->load()) return false;

  if (migratedProgress) {
    const std::string temporary = cachePath + "/progress.bin.tmp";
    bool written = false;
    {
      HalFile out;
      written = Storage.openFileForWrite("TXT", temporary, out) &&
                out.write(migratedProgress->data(), migratedProgress->size()) == migratedProgress->size();
      out.flush();
    }
    if (!written || !Storage.replaceFile(temporary.c_str(), (cachePath + "/progress.bin").c_str())) {
      Storage.remove(temporary.c_str());
      LOG_ERR("TXT", "Failed to write migrated TXT progress; keeping old record");
    }
  }
  LOG_DBG("TXT", "Chapter-spine TXT cache: %d spines, %u chapters", spineCount, static_cast<unsigned>(chapterCount));
  return Storage.writeFile((cachePath + "/txt-cache-version").c_str(), "5");
}
}  // namespace

bool Txt::buildTxtCache(const std::string& filepath, const std::string& cachePath,
                        std::unique_ptr<BookMetadataCache>& bookMetadataCache, LoadProgress progress) {
  LOG_DBG("TXT", "Build TXT/MD metadata: %s", filepath.c_str());
#ifdef SAMOS_PRODUCT
  // .txt gets the chapter-spine layout; Markdown keeps the single spine
  // (its formatter carries state across headings and its resume checkpoint
  // is whole-book), as do non-SamOS builds.
  if (FsHelpers::hasTxtExtension(filepath)) {
    return buildChapterSpineTxtCache(filepath, cachePath, bookMetadataCache, progress);
  }
#endif

#ifdef SAMOS_LEGACY_PRODUCT
  if (FsHelpers::hasMarkdownExtension(filepath)) {
    char version[4] = {};
    if (Storage.readFileToBuffer((cachePath + "/txt-cache-version").c_str(), version, sizeof(version)) == 1 &&
        (version[0] == '2' || version[0] == '3' || version[0] == '4')) {
      Txt txt(filepath, "/.crosspoint");
      if (!txt.load() || txt.getFileSize() >= UINT32_MAX ||
          txt_progress::preserveReflowSource(cachePath.c_str(), txt.getFileSize()) ==
              txt_progress::LegacyResult::Failed) {
        LOG_ERR("TXT", "MD resume failed; keeping old progress/map");
        return false;
      }
    }
  }
#endif

  if (!Storage.exists(cachePath.c_str())) {
    Storage.mkdir(cachePath.c_str());
  } else {
    invalidateCache(cachePath);
  }

  if (!bookMetadataCache->beginWrite()) {
    LOG_ERR("TXT", "Metadata begin failed");
    return false;
  }

  if (!bookMetadataCache->beginContentOpfPass()) {
    LOG_ERR("TXT", "Begin content.opf failed");
    return false;
  }

  bookMetadataCache->createSpineEntry("content.html");

  if (!bookMetadataCache->endContentOpfPass()) {
    LOG_ERR("TXT", "End content.opf failed");
    return false;
  }

  if (!bookMetadataCache->beginTocPass()) {
    LOG_ERR("TXT", "Begin TOC failed");
    return false;
  }

  const std::string title = FsHelpers::getFileNameWithoutExtension(filepath);
  bookMetadataCache->createTocEntry(title, "content.html", "", 0);
  Txt txt(filepath, "/.crosspoint");
  HalFile chapters;
  txt_encoding::Encoding encoding = txt_encoding::Encoding::Unknown;
  uint32_t count = 0;
  if (!progress.reportPercent(10)) return false;
  if (!openChapters(txt, chapters, encoding, count, progress) || count >= UINT16_MAX - 1) return false;
  if (!progress.reportPercent(75)) return false;
#ifdef SAMOS_LEGACY_PRODUCT
  const bool markdown = FsHelpers::hasMarkdownExtension(filepath);
#endif
  // Sequential walk: openChapterIndex validated and rewound the handle;
  // per-record seek+read here doubled the chapter-index SD transactions.
  if (!txt.seekFirstChapter(chapters)) return false;
  for (uint32_t chapterIndex = 0; chapterIndex < count; ++chapterIndex) {
    txt_chapter_index::Record chapter;
    if (!txt.readNextChapter(chapters, chapter)) return false;
    char anchor[32];
    snprintf(anchor, sizeof(anchor), "txt-%u", static_cast<unsigned>(chapter.sourceOffset));
    uint8_t level = 0;
#ifdef SAMOS_LEGACY_PRODUCT
    if (markdown) {
      const auto title = txt_chapter_index::markdownTitle(chapter.title, level);
      // inlineText reads and consumes forward; its output never grows the input.
      MarkdownFormatter::plainText(title, chapter.title);
    }
#endif
    bookMetadataCache->createTocEntry(chapter.title, "content.html", anchor, level);
  }

  if (!bookMetadataCache->endTocPass()) {
    LOG_ERR("TXT", "End TOC failed");
    return false;
  }

  if (!bookMetadataCache->endWrite()) {
    LOG_ERR("TXT", "Metadata end failed");
    return false;
  }

  BookMetadataCache::BookMetadata bookMetadata;
  bookMetadata.title = utf8ComposeNfc(title);
  bookMetadata.language = "en";

  std::string companionCover = findCompanionCoverImage(filepath);
  if (!companionCover.empty()) {
    bookMetadata.coverItemHref = companionCover;
  }

  if (!progress.reportPercent(90)) return false;
  if (!bookMetadataCache->buildBookBin(filepath, bookMetadata)) {
    LOG_ERR("TXT", "book.bin build failed");
    return false;
  }

  bookMetadataCache->cleanupTmpFiles();

  bookMetadataCache = makeUniqueNoThrow<BookMetadataCache>(cachePath);
  if (bookMetadataCache) bookMetadataCache->setSourcePath(filepath);
  if (!bookMetadataCache || !bookMetadataCache->load()) {
    LOG_ERR("TXT", "Cache reload failed");
    return false;
  }

  if (!Storage.writeFile((cachePath + "/txt-cache-version").c_str(),
#ifdef SAMOS_PRODUCT
                         FsHelpers::hasMarkdownExtension(filepath) ? "6" : "4"))
#elif defined(SAMOS_LEGACY_PRODUCT)
                         FsHelpers::hasMarkdownExtension(filepath) ? "5" :
                                                                   "2"))
#else
                         "2"))
#endif
    return false;
  return true;
}
