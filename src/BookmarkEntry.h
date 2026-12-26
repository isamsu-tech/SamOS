#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

// A single bookmark entry — a position in a book.
struct BookmarkEntry {
  static constexpr std::size_t MAX_NAME_LENGTH = 128;

  std::string xpath;    // XPath-like progress string
  std::string summary;  // First few words of a page to help identify it
  std::string name;     // Optional user-provided label
  float percentage;     // Progress percentage (0.0 to 1.0)

  uint16_t computedSpineIndex = 0;        // Spine index at the time of bookmarking
  uint16_t computedChapterPageCount = 0;  // Total page count of the chapter at the time of bookmarking
  uint16_t computedChapterProgress = 0;   // Number of pages into the chapter at the time of bookmarking

  // Exact visible-codepoint offset of the bookmarked page within its spine. Unlike the page
  // number above it is immune to re-pagination, so it lands on the right page under any
  // font/margin/orientation. Absent (hasVisibleTextOffset == false) for pre-offset bookmarks.
  bool hasVisibleTextOffset = false;
  uint32_t visibleTextOffset = 0;

  // Spine-layout generation the coordinates above belong to. 0 = legacy
  // (for TXT: the pre-v3.6 single spine, whole-book visible offset);
  // 1 = chapter-spine TXT (spine = chapter, offset spine-local). A legacy
  // bookmark in a chapter-spine book must land by percentage, never by
  // feeding its whole-book offset to a chapter spine.
  uint16_t spineLayoutVersion = 0;
};
