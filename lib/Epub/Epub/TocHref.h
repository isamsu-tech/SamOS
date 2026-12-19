#pragma once

// Tolerant href -> spine matching for EPUB TOC entries and internal links.
//
// A TOC href and the spine href it points at are written by different parts
// of the producing tool (nav/NCX vs OPF manifest), and real books disagree
// about case ("Text/Chapter1.xhtml" vs "text/chapter1.xhtml") or about the
// directory prefix (NCX in a subfolder, hrefs relative to the OPF). Exact
// matching alone left every chapter of such a book with spineIndex == -1:
// the contents list rendered but no row could be jumped to.
//
// Resolution order, strictest first:
//   1. exact match (first spine entry wins, as before);
//   2. ASCII case-insensitive full-path match, only when unique;
//   3. ASCII case-insensitive file-name match, only when unique.
// A non-unique fallback never guesses: two spine files that differ only by
// case, or share a file name in different folders, stay unmatched rather
// than jumping to the wrong chapter.
//
// Callers feed spine hrefs one at a time (SD-backed entries are never all
// materialised) and read result() at the end. Paths are expected to be
// normalised already (FsHelpers::normalisePath drops "." and resolves "..").

#include <cstdint>
#include <string>
#include <string_view>

namespace toc_href {

inline char asciiLower(const char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

inline bool equalCaseInsensitive(const std::string_view a, const std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (asciiLower(a[i]) != asciiLower(b[i])) return false;
  }
  return true;
}

inline std::string_view basename(const std::string_view path) {
  const size_t slash = path.find_last_of('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

// FNV-1a 64 over the ASCII-lowercased bytes; lets the large-book index in
// BookMetadataCache answer case-insensitive lookups without storing hrefs.
inline uint64_t hashCaseInsensitive(const std::string_view s) {
  uint64_t hash = 14695981039346656037ull;
  for (const char c : s) {
    hash ^= static_cast<uint8_t>(asciiLower(c));
    hash *= 1099511628211ull;
  }
  return hash;
}

class HrefMatcher {
 public:
  explicit HrefMatcher(std::string target) : target_(std::move(target)), targetBase_(basename(target_)) {}

  void consider(const int spineIndex, const std::string_view spineHref) {
    if (spineHref.empty()) return;
    if (exact_ < 0 && spineHref == target_) exact_ = spineIndex;
    if (equalCaseInsensitive(spineHref, target_)) {
      if (caseInsensitiveCount_ == 0) caseInsensitive_ = spineIndex;
      ++caseInsensitiveCount_;
    }
    if (!targetBase_.empty() && equalCaseInsensitive(basename(spineHref), targetBase_)) {
      if (basenameCount_ == 0) basenameIndex_ = spineIndex;
      ++basenameCount_;
    }
  }

  int result() const {
    if (exact_ >= 0) return exact_;
    if (caseInsensitiveCount_ == 1) return caseInsensitive_;
    if (basenameCount_ == 1) return basenameIndex_;
    return -1;
  }

 private:
  std::string target_;
  std::string_view targetBase_;  // view into target_
  int exact_ = -1;
  int caseInsensitive_ = -1;
  int caseInsensitiveCount_ = 0;
  int basenameIndex_ = -1;
  int basenameCount_ = 0;
};

}  // namespace toc_href
