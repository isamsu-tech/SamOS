#pragma once

// ±100-chapter jump targets for the chapter-selection lists. Long web novels
// run to thousands of TOC entries, so paging a screen at a time (or swiping)
// is hopeless for reaching a far chapter; the jump bar (ChapterJumpBar.h)
// hops between hundred-chapter boundaries instead. Pure index math, kept
// host-testable like ChapterPosition.h.
//
// Indexes are 0-based TOC rows; boundaries are the 1-based chapter numbers a
// reader counts in (100, 200, ...). Forward from chapter 250 (row 249) lands
// on chapter 300 (row 299); already on a boundary, it hops a full hundred
// more (300 -> 400). Backward is symmetric (300 -> 200, 201 -> 200,
// 100 -> chapter 1). Past either end the target clamps to the last/first
// row, so target() == current means "nowhere to jump" and the caller
// disables that button.
namespace chapter_jump {

inline constexpr int kStep = 100;

// Only offer the bar when a jump can skip somewhere: with at most kStep
// rows the whole list is already within one hop, and the bar would just
// cost a list row on every short book.
constexpr bool visible(const int total) { return total > kStep; }

// Row index a ±kStep jump from `currentIndex` lands on, clamped to
// [0, total). `direction` > 0 jumps forward, < 0 backward, 0 stays.
constexpr int target(const int currentIndex, const int total, const int direction) {
  if (total <= 0) return 0;
  const int current = currentIndex < 0 ? 0 : (currentIndex >= total ? total - 1 : currentIndex);
  if (direction == 0) return current;
  const int chapter = current + 1;  // 1-based, as counted by the reader
  const int boundary = direction > 0 ? (chapter / kStep + 1) * kStep : ((chapter - 1) / kStep) * kStep;
  const int index = boundary - 1;  // back to a 0-based row; 0 boundary -> -1
  if (index < 0) return 0;
  if (index >= total) return total - 1;
  return index;
}

}  // namespace chapter_jump
