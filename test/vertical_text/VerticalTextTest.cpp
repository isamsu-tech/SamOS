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
  // Traditional Chinese faces centre sentence punctuation in its em box, so
  // it draws upright like any other glyph -- no positional nudge.
  EXPECT_EQ(classify(0x3002), GlyphKind::Upright);          // 。
  EXPECT_EQ(classify(0x3001), GlyphKind::Upright);          // 、
  EXPECT_EQ(classify(0xFF0C), GlyphKind::Upright);          // ，
  EXPECT_EQ(classify(0xFF0E), GlyphKind::Upright);          // ．
  EXPECT_EQ(classify(0xFF1A), GlyphKind::Upright);          // ：
  EXPECT_EQ(classify(0xFF1B), GlyphKind::Upright);          // ；
  EXPECT_EQ(classify(0x300C), GlyphKind::RotatedBracket);   // 「
  EXPECT_EQ(classify(0x300D), GlyphKind::RotatedBracket);   // 」
  EXPECT_EQ(classify(0x3010), GlyphKind::RotatedBracket);   // 【
  EXPECT_EQ(classify(0x3011), GlyphKind::RotatedBracket);   // 】
  EXPECT_EQ(classify(0xFF08), GlyphKind::RotatedBracket);   // （
  EXPECT_EQ(classify(0x2014), GlyphKind::RotatedBracket);   // —
  EXPECT_EQ(classify(0x2026), GlyphKind::RotatedBracket);   // …
  EXPECT_EQ(classify(0x5B57), GlyphKind::Upright);          // 字
  EXPECT_EQ(classify(0xFF01), GlyphKind::Upright);          // ！
  EXPECT_EQ(classify(0xFF1F), GlyphKind::Upright);          // ？
}

TEST(VerticalText, RotatedCounterpartSwapsBracketPairs) {
  // Drawing the counterpart through the renderer's rotation is what makes
  // an opening bracket open downward (and a closing one upward) instead of
  // the reverse.
  EXPECT_EQ(rotatedCounterpart(0x300C), 0x300Du);  // 「 drawn as 」
  EXPECT_EQ(rotatedCounterpart(0x300D), 0x300Cu);  // 」 drawn as 「
  EXPECT_EQ(rotatedCounterpart(0x300E), 0x300Fu);  // 『
  EXPECT_EQ(rotatedCounterpart(0x300F), 0x300Eu);  // 』
  EXPECT_EQ(rotatedCounterpart(0x3010), 0x3011u);  // 【
  EXPECT_EQ(rotatedCounterpart(0x3011), 0x3010u);  // 】
  EXPECT_EQ(rotatedCounterpart(0xFF08), 0xFF09u);  // （
  EXPECT_EQ(rotatedCounterpart(0xFF09), 0xFF08u);  // ）
  EXPECT_EQ(rotatedCounterpart(0x300A), 0x300Bu);  // 《
  EXPECT_EQ(rotatedCounterpart(0x300B), 0x300Au);  // 》
  // Every classified bracket maps to a classified bracket, and swapping
  // twice returns the original; unpaired marks map to themselves.
  for (uint32_t cp = 0x2000; cp <= 0xFFEF; cp++) {
    if (classify(cp) != GlyphKind::RotatedBracket) continue;
    EXPECT_EQ(classify(rotatedCounterpart(cp)), GlyphKind::RotatedBracket) << "U+" << std::hex << cp;
    EXPECT_EQ(rotatedCounterpart(rotatedCounterpart(cp)), cp) << "U+" << std::hex << cp;
  }
  EXPECT_EQ(rotatedCounterpart(0x2014), 0x2014u);  // —
  EXPECT_EQ(rotatedCounterpart(0x2026), 0x2026u);  // …
  EXPECT_EQ(rotatedCounterpart(0xFF5E), 0xFF5Eu);  // ～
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
