#pragma once

#include <string>

namespace BookCoverLoader {

// The thumb_[HEIGHT].bmp template path for a book, derived from its path
// alone (no parsing, no generation). Empty for formats without covers.
// Lets callers whose stored cover path is empty (older recents entries)
// still find/generate the thumbnail instead of giving up on the cover.
std::string thumbTemplatePath(const std::string& bookPath);
std::string ensureThumbnail(const std::string& bookPath, int height, bool* generated = nullptr);
std::string ensureFullCover(const std::string& bookPath, std::string* title = nullptr, std::string* author = nullptr,
                            bool* generated = nullptr);

}  // namespace BookCoverLoader
