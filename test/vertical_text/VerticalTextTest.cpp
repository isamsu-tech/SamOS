#include <gtest/gtest.h>

#include "Epub/Epub/VerticalText.h"

using namespace vertical_text;

TEST(VerticalText, ColumnsProgressRightToLeft) {
  // Content box x=20..460, column width 36: stack offsets 0, 36, 72 are
  // successive columns, each further left.
  EXPECT_EQ(columnLeft(20, 440, 0, 36), 424);
  EXPECT_EQ(columnLeft(20, 440, 36, 36), 388);
  EXPECT_EQ(columnLeft(20, 440, 72, 36), 352);
  EXPECT_GE(columnLeft(20, 440, 396, 36), 20);
}

TEST(VerticalText, GlyphClassification) {
  EXPECT_EQ(classify(0x3002), GlyphKind::SentencePunct);    // 。
  EXPECT_EQ(classify(0x3001), GlyphKind::SentencePunct);    // 、
  EXPECT_EQ(classify(0xFF1B), GlyphKind::SentencePunct);    // ；
  EXPECT_EQ(classify(0x300C), GlyphKind::RotatedBracket);   // 「
  EXPECT_EQ(classify(0x300D), GlyphKind::RotatedBracket);   // 」
  EXPECT_EQ(classify(0xFF08), GlyphKind::RotatedBracket);   // （
  EXPECT_EQ(classify(0x2014), GlyphKind::RotatedBracket);   // —
  EXPECT_EQ(classify(0x2026), GlyphKind::RotatedBracket);   // …
  EXPECT_EQ(classify(0x5B57), GlyphKind::Upright);          // 字
  EXPECT_EQ(classify(0xFF01), GlyphKind::Upright);          // ！
  EXPECT_EQ(classify(0xFF1F), GlyphKind::Upright);          // ？
}

TEST(VerticalText, RotatedRunCodepoints) {
  EXPECT_TRUE(isRotatedRunCodepoint('a'));
  EXPECT_TRUE(isRotatedRunCodepoint('9'));
  EXPECT_TRUE(isRotatedRunCodepoint(','));
  EXPECT_TRUE(isRotatedRunCodepoint('.'));
  EXPECT_FALSE(isRotatedRunCodepoint(0x5B57));  // 字 breaks a Latin run
  EXPECT_TRUE(isAsciiAlnum('Z'));
  EXPECT_FALSE(isAsciiAlnum('.'));
}
