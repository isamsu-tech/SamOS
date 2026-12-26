#include "BookCoverLoader.h"

#include <Bitmap.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Xtc.h>

namespace BookCoverLoader {
namespace {

enum class CachedCoverState { Missing, Ready, Terminal };

CachedCoverState inspectCachedCover(const std::string& path) {
  if (!Storage.exists(path.c_str())) return CachedCoverState::Missing;

  {
    HalFile file;
    if (!Storage.openFileForRead("COVER", path, file)) return CachedCoverState::Terminal;
    // An empty file is the legacy "no cover" marker, not a cover: it falls
    // through to the invalid-cache removal below so generation retries.
    // Current failures are recorded by Epub's versioned marker instead.
    if (file.fileSize() > 0) {
      Bitmap bitmap(file);
      if (bitmap.parseHeaders() == BmpReaderError::Ok && bitmap.getWidth() > 0 && bitmap.getHeight() > 0) {
        return CachedCoverState::Ready;
      }
    }
  }

  if (!Storage.remove(path.c_str())) {
    LOG_ERR("COVER", "Failed to remove invalid cover: %s", path.c_str());
    return CachedCoverState::Terminal;
  }
  return CachedCoverState::Missing;
}

template <typename Generate>
std::string ensureCachedCover(const std::string& path, bool* generated, Generate&& generate) {
  if (generated) *generated = false;
  const CachedCoverState state = inspectCachedCover(path);
  if (state == CachedCoverState::Ready) return path;
  if (state == CachedCoverState::Terminal || !generate()) return "";
  if (inspectCachedCover(path) != CachedCoverState::Ready) return "";
  if (generated) *generated = true;
  return path;
}

}  // namespace

std::string thumbTemplatePath(const std::string& bookPath) {
  if (FsHelpers::hasReflowableBookExtension(bookPath)) {
    Epub epub(bookPath, "/.crosspoint");
    return epub.getThumbBmpPath();
  }
  if (FsHelpers::hasXtcExtension(bookPath)) {
    Xtc xtc(bookPath, "/.crosspoint");
    return xtc.getThumbBmpPath();
  }
  return "";
}

std::string ensureThumbnail(const std::string& bookPath, const int height, bool* generated) {
  if (generated) *generated = false;
  if (height <= 0 || !Storage.exists(bookPath.c_str())) return "";

  // EPUB and TXT/MD share the Epub cache path (epub_<hash>/thumb_<h>.bmp)
  // that home, recent, and the reader already reference. Generation reads
  // the cover from source -- OPF/guide/first-spine for EPUB, same-name
  // companion image for TXT/MD -- without building the reading cache.
  if (FsHelpers::hasReflowableBookExtension(bookPath)) {
    Epub epub(bookPath, "/.crosspoint");
    const std::string path = epub.getThumbBmpPath(height);
    return ensureCachedCover(path, generated, [&]() { return epub.generateThumbBmpFromSource(height); });
  }

  if (FsHelpers::hasXtcExtension(bookPath)) {
    Xtc xtc(bookPath, "/.crosspoint");
    const std::string path = xtc.getThumbBmpPath(height);
    return ensureCachedCover(path, generated, [&]() {
      if (!xtc.load()) return false;
      xtc.setupCacheDir();
      return xtc.generateThumbBmp(height);
    });
  }

  return "";
}

std::string ensureFullCover(const std::string& bookPath, std::string* title, std::string* author, bool* generated) {
  if (title) title->clear();
  if (author) author->clear();
  if (generated) *generated = false;
  if (!Storage.exists(bookPath.c_str())) return "";

  if (FsHelpers::hasReflowableBookExtension(bookPath)) {
    Epub epub(bookPath, "/.crosspoint");
    const std::string path = epub.getCoverBmpPath();
    // Metadata without building the reading cache; generateCoverBmp
    // resolves the cover href itself (re-reading the OPF when the cached
    // href is empty, fresh companion lookup for TXT/MD).
    if (title || author) {
      std::string loadedTitle;
      std::string loadedAuthor;
      if (epub.loadMetadata(loadedTitle, loadedAuthor)) {
        if (title) *title = loadedTitle;
        if (author) *author = loadedAuthor;
      }
    }
    return ensureCachedCover(path, generated, [&]() {
      epub.setupCacheDir();
      return epub.generateCoverBmp();
    });
  }

  if (FsHelpers::hasXtcExtension(bookPath)) {
    Xtc xtc(bookPath, "/.crosspoint");
    const std::string path = xtc.getCoverBmpPath();
    return ensureCachedCover(path, generated, [&]() {
      if (!xtc.load()) return false;
      xtc.setupCacheDir();
      if (title) *title = xtc.getTitle();
      if (author) *author = xtc.getAuthor();
      return xtc.generateCoverBmp();
    });
  }

  return "";
}

}  // namespace BookCoverLoader
