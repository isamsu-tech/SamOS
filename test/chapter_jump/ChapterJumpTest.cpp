#include <gtest/gtest.h>

#include "src/activities/reader/ChapterJump.h"

// ±100 jump targets for the chapter-selection lists. Rows are 0-based;
// boundaries are 1-based chapter numbers (100, 200, ...), so chapter 250
// is row 249 and jumps forward to chapter 300, row 299.

namespace {
constexpr int kTotal = 2000;
}

TEST(ChapterJumpTest, ForwardToNextBoundary) {
  EXPECT_EQ(chapter_jump::target(249, kTotal, +1), 299);  // ch.250 -> ch.300
  EXPECT_EQ(chapter_jump::target(0, kTotal, +1), 99);     // ch.1 -> ch.100
  EXPECT_EQ(chapter_jump::target(98, kTotal, +1), 99);    // ch.99 -> ch.100
  EXPECT_EQ(chapter_jump::target(100, kTotal, +1), 199);  // ch.101 -> ch.200
}

TEST(ChapterJumpTest, ForwardFromBoundaryHopsFullHundred) {
  EXPECT_EQ(chapter_jump::target(99, kTotal, +1), 199);   // ch.100 -> ch.200
  EXPECT_EQ(chapter_jump::target(299, kTotal, +1), 399);  // ch.300 -> ch.400
}

TEST(ChapterJumpTest, BackwardToPreviousBoundary) {
  EXPECT_EQ(chapter_jump::target(249, kTotal, -1), 199);  // ch.250 -> ch.200
  EXPECT_EQ(chapter_jump::target(200, kTotal, -1), 199);  // ch.201 -> ch.200
  EXPECT_EQ(chapter_jump::target(100, kTotal, -1), 99);   // ch.101 -> ch.100
}

TEST(ChapterJumpTest, BackwardFromBoundaryHopsFullHundred) {
  EXPECT_EQ(chapter_jump::target(299, kTotal, -1), 199);  // ch.300 -> ch.200
  EXPECT_EQ(chapter_jump::target(199, kTotal, -1), 99);   // ch.200 -> ch.100
  EXPECT_EQ(chapter_jump::target(99, kTotal, -1), 0);     // ch.100 -> ch.1
}

TEST(ChapterJumpTest, ClampsPastEitherEnd) {
  // 350 chapters: forward from ch.320 would pass the end, land on the last.
  EXPECT_EQ(chapter_jump::target(319, 350, +1), 349);
  EXPECT_EQ(chapter_jump::target(349, 350, +1), 349);  // already last: no move
  EXPECT_EQ(chapter_jump::target(0, 350, -1), 0);      // already first: no move
  EXPECT_EQ(chapter_jump::target(50, 350, -1), 0);     // ch.51 -> ch.1
}

TEST(ChapterJumpTest, RepeatedJumpsChain) {
  int index = 249;  // ch.250
  index = chapter_jump::target(index, kTotal, +1);
  index = chapter_jump::target(index, kTotal, +1);
  EXPECT_EQ(index, 399);  // ch.400
  index = chapter_jump::target(index, kTotal, -1);
  EXPECT_EQ(index, 299);  // back to ch.300
}

TEST(ChapterJumpTest, BarOnlyWhenLongerThanOneStep) {
  EXPECT_FALSE(chapter_jump::visible(0));
  EXPECT_FALSE(chapter_jump::visible(100));
  EXPECT_TRUE(chapter_jump::visible(101));
  EXPECT_TRUE(chapter_jump::visible(kTotal));
}

TEST(ChapterJumpTest, DegenerateInputs) {
  EXPECT_EQ(chapter_jump::target(0, 0, +1), 0);
  EXPECT_EQ(chapter_jump::target(10, kTotal, 0), 10);
  EXPECT_EQ(chapter_jump::target(-5, kTotal, +1), 99);        // clamped to ch.1 first
  EXPECT_EQ(chapter_jump::target(kTotal + 5, kTotal, -1), 1899);  // clamped to last, then back
}

TEST(ChapterJumpTest, EvaluatesAtCompileTime) {
  static_assert(chapter_jump::target(249, 2000, +1) == 299);
  static_assert(chapter_jump::target(299, 2000, -1) == 199);
  static_assert(chapter_jump::visible(101));
  static_assert(!chapter_jump::visible(100));
}
