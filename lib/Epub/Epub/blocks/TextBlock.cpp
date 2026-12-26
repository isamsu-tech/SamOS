#include "TextBlock.h"

#include <BidiUtils.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <MemoryManager.h>
#include <Serialization.h>
#include <Utf8.h>

#include <algorithm>
#include <cstring>

#include "../../../../src/fontIds.h"
#include "../VerticalText.h"
#ifdef SAMOS_PRODUCT
#include <ZhConvert.h>
#endif

size_t TextBlock::arenaSize(const uint16_t wordCount, const bool hasFocus, const uint16_t textBytes) {
  // Layout documented in TextBlock.h: 16-bit arrays first, then 8-bit arrays, then text.
  size_t size = static_cast<size_t>(wordCount) * (sizeof(uint16_t) + sizeof(int16_t) + sizeof(uint8_t));
  if (hasFocus) {
    size += static_cast<size_t>(wordCount) * (sizeof(uint16_t) + sizeof(uint8_t));
  }
  return size + textBytes;
}

void TextBlock::bindArenaPointers() {
  uint8_t* base = arena.get();
  const size_t wc = numWords;
  textOffArr = reinterpret_cast<const uint16_t*>(base);
  xposArr = reinterpret_cast<const int16_t*>(base + wc * 2);
  size_t off = wc * 4;
  if (focusPresent) {
    focusSuffixXArr = reinterpret_cast<const uint16_t*>(base + off);
    off += wc * 2;
  }
  stylesArr = base + off;
  off += wc;
  if (focusPresent) {
    focusBoundaryArr = base + off;
    off += wc;
  }
  textArr = reinterpret_cast<const char*>(base + off);
}

TextBlock::TextBlock(const std::vector<std::string>& words, const std::vector<int16_t>& wordXpos,
                     const std::vector<EpdFontFamily::Style>& wordStyles, const std::vector<uint8_t>& focusBoundary,
                     const std::vector<uint16_t>& focusSuffixX, const BlockStyle& blockStyle,
                     std::vector<std::string> rubyTexts, std::vector<LinkSpan> linkSpans)
    : blockStyle(blockStyle), rubyTexts(std::move(rubyTexts)), linkSpans(std::move(linkSpans)) {
  // Same invariant as deserialize(): a block never holds an all-empty rubyTexts, so a
  // ruby-less line costs nothing beyond its arena. The layout engine hands one over for
  // every line it extracts, ruby or not; release it here rather than carrying it for the
  // block's lifetime. Move-assigning an empty vector frees the buffer (clear() would not).
  if (!hasRuby()) {
    this->rubyTexts = std::vector<std::string>{};
  }

  // Focus annotations are optional: empty vectors mean no word in this block has a split.
  // When present, they must be sized in lockstep with words[].
  const bool hasFocus = !focusBoundary.empty();
  if (words.size() != wordXpos.size() || words.size() != wordStyles.size() || words.size() > 10000 ||
      (hasFocus && (words.size() != focusBoundary.size() || words.size() != focusSuffixX.size()))) {
    LOG_ERR("TXB", "Construction failed: size mismatch (words=%u, xpos=%u, styles=%u, boundary=%u, suffixX=%u)",
            static_cast<uint32_t>(words.size()), static_cast<uint32_t>(wordXpos.size()),
            static_cast<uint32_t>(wordStyles.size()), static_cast<uint32_t>(focusBoundary.size()),
            static_cast<uint32_t>(focusSuffixX.size()));
    isValid = false;
    return;
  }

  numWords = static_cast<uint16_t>(words.size());
  focusPresent = hasFocus;
  if (numWords == 0) {
    return;  // valid empty block, no arena
  }

  // Pass 1: total text size, one NUL per word. A line is at most a physical
  // row of the page, so uint16_t offsets are ample; reject anything larger.
  size_t totalText = 0;
  for (const auto& w : words) totalText += w.size() + 1;
  if (totalText > UINT16_MAX) {
    LOG_ERR("TXB", "Construction failed: text size %u exceeds arena limit", static_cast<uint32_t>(totalText));
    numWords = 0;
    focusPresent = false;
    isValid = false;
    return;
  }
  textBytes = static_cast<uint16_t>(totalText);

  const size_t size = arenaSize(numWords, focusPresent, textBytes);
  arena = makeUniqueNoThrow<uint8_t[]>(size);
  if (!arena) {
    // Evict rebuildable caches (SD-font mini data, render glyph cache) and
    // retry once before declaring the line lost.
    freeink::MemoryManager::instance().ensureFree(size + 4 * 1024);
    arena = makeUniqueNoThrow<uint8_t[]>(size);
  }
  if (!arena) {
    LOG_ERR("TXB", "OOM: arena %u bytes", static_cast<uint32_t>(size));
    numWords = 0;
    textBytes = 0;
    focusPresent = false;
    isValid = false;
    return;
  }
  bindArenaPointers();

  // Pass 2: fill. Mutable aliases of the const views bound above.
  auto* textOff = const_cast<uint16_t*>(textOffArr);
  auto* xpos = const_cast<int16_t*>(xposArr);
  auto* styles = const_cast<uint8_t*>(stylesArr);
  auto* text = const_cast<char*>(textArr);
  uint16_t off = 0;
  for (uint16_t i = 0; i < numWords; i++) {
    textOff[i] = off;
    xpos[i] = wordXpos[i];
    styles[i] = static_cast<uint8_t>(wordStyles[i]);
    memcpy(text + off, words[i].data(), words[i].size());
    off += static_cast<uint16_t>(words[i].size());
    text[off++] = '\0';
  }
  if (focusPresent) {
    auto* suffixX = const_cast<uint16_t*>(focusSuffixXArr);
    auto* boundary = const_cast<uint8_t*>(focusBoundaryArr);
    for (uint16_t i = 0; i < numWords; i++) {
      suffixX[i] = focusSuffixX[i];
      boundary[i] = focusBoundary[i];
    }
  }
}

bool TextBlock::hasRuby() const {
  for (const auto& rt : rubyTexts) {
    if (!rt.empty()) return true;
  }
  return false;
}

void TextBlock::render(const GfxRenderer& renderer, const int fontId, const int x, const int y) const {
  if (!isValid) {
    LOG_ERR("TXB", "Render skipped: invalid block");
    return;
  }
  const int8_t tracking = blockStyle.characterSpacing;

  const bool scanning = renderer.isFontCacheScanning();
  const bool hasRubyText = hasRuby();
  const int ascender = renderer.getFontAscenderSize(fontId);
  const int rubyShift = hasRubyText ? (ascender / 2) : 0;

  // Resolve ruby positions. Layout (extractLine) has already reserved extraStartOffset on the
  // left and extraEndOffset on the right, so the centered rubyX is always within the page margins.
  struct RubyDrawInfo {
    int x;
    std::string text;
    BidiUtils::BidiBaseDir baseDir;
  };
  std::vector<RubyDrawInfo> rubies;
  if (hasRubyText) {
    rubies.resize(numWords);
    for (uint16_t i = 0; i < numWords; i++) {
      if (i < rubyTexts.size() && !rubyTexts[i].empty() && (wordStyle(i) & EpdFontFamily::RUBY_CONTINUE) == 0) {
        int groupWordCount = 1;
        while (i + groupWordCount < numWords && (wordStyle(i + groupWordCount) & EpdFontFamily::RUBY_CONTINUE) != 0) {
          groupWordCount++;
        }
        int groupActualWidth = 0;
        for (int k = 0; k < groupWordCount; ++k) {
          groupActualWidth += renderer.getTextAdvanceX(fontId, wordText(i + k), wordStyle(i + k), tracking);
        }
        const int rubyWidth = renderer.getTextAdvanceX(fontId, rubyTexts[i].c_str(), EpdFontFamily::SUP, tracking);
        const int leaderWordX = xposArr[i] + x;
        const auto baseDir =
            static_cast<BidiUtils::BidiBaseDir>(BidiUtils::detectParagraphLevel(wordText(i), blockStyle.isRtl ? 1 : 0));
        rubies[i] = {leaderWordX - (rubyWidth - groupActualWidth) / 2, rubyTexts[i], baseDir};
        i += groupWordCount - 1;
      }
    }
  }

  struct DecorationLineTracker {
    EpdFontFamily::Style style;
    int yOffset;
    int startX = -1;
    int endX = -1;
    int yPos = 0;

    bool active() const { return startX != -1; }
    void reset() {
      startX = -1;
      endX = -1;
      yPos = 0;
    }
  };

  DecorationLineTracker decorationLines[] = {
      {EpdFontFamily::UNDERLINE, ascender + 2},
      {EpdFontFamily::STRIKETHROUGH, ascender * 4 / 5},
  };

  const auto flushDecoration = [&](DecorationLineTracker& line) {
    if (line.active()) {
      renderer.drawLine(line.startX, line.yPos, line.endX, line.yPos, 2, true);
      line.reset();
    }
  };
  const auto flushDecorations = [&]() {
    for (auto& line : decorationLines) {
      flushDecoration(line);
    }
  };

  for (uint16_t i = 0; i < numWords; i++) {
    const char* word = wordText(i);
#ifdef SAMOS_PRODUCT
    // SamOS Simplified/Traditional display conversion: equal-length
    // in-place substitution on a copy, so layout, offsets and caches
    // never change. Phrases spanning a line break convert per word
    // (single-character mapping still applies).
    static char convertedWord[512];
    if (zh_convert_get_mode() != ZH_CONVERT_OFF) {
      const size_t wordLen = wordTextLen(i);
      if (wordLen > 0 && wordLen < sizeof(convertedWord)) {
        memcpy(convertedWord, word, wordLen + 1);
        zh_convert_utf8_inplace(convertedWord, wordLen, zh_convert_get_mode());
        word = convertedWord;
      }
    }
#endif
    const int wordX = xposArr[i] + x;
    const EpdFontFamily::Style currentStyle = wordStyle(i);
    const auto baseDir =
        static_cast<BidiUtils::BidiBaseDir>(BidiUtils::detectParagraphLevel(word, blockStyle.isRtl ? 1 : 0));
    const uint8_t boundary = focusBoundary(i);

    // SUP/SUB shift the baseline passed to drawText; the glyph is also scaled 50% inside
    // drawText, so these offsets are chosen relative to the full-size ascender:
    //   SUP: raise by 40% of ascender — sits clearly above the cap-height
    //   SUB: lower by 25% of ascender — descends below baseline without clashing with ascenders below
    int wordY = y + rubyShift;
    if ((currentStyle & EpdFontFamily::SUP) != 0) {
      wordY -= ascender * 2 / 5;
    } else if ((currentStyle & EpdFontFamily::SUB) != 0) {
      wordY += ascender / 4;
    }

    const int drawX = wordX;

    if (boundary > 0) {
      // Focus split: draw bold prefix, then the regular suffix at a pre-computed x offset.
      // The bold prefix is bounded to 9 codepoints by the clamp on targetBoldChars in
      // ParsedText::addWord; 9 UTF-8 codepoints occupy at most 9 * 4 = 36 bytes, +1 for null = 37.
      // suffixX is computed at cache-creation time to avoid font metric lookups at render time.
      static constexpr size_t MAX_FOCUS_PREFIX_BYTES = 9 * 4 + 1;
      char boldBuf[40];
      static_assert(sizeof(boldBuf) >= MAX_FOCUS_PREFIX_BYTES,
                    "boldBuf too small for max focus prefix (9 codepoints * 4 UTF-8 bytes + null)");
      const auto boldStyle = static_cast<EpdFontFamily::Style>(currentStyle | EpdFontFamily::BOLD);
      const size_t boldLen =
          std::min<size_t>({static_cast<size_t>(boundary), static_cast<size_t>(wordTextLen(i)), sizeof(boldBuf) - 1});
      memcpy(boldBuf, word, boldLen);
      boldBuf[boldLen] = '\0';
      renderer.drawText(fontId, drawX, wordY, boldBuf, true, boldStyle, baseDir, tracking);
      const int suffixX = drawX + focusSuffixXArr[i];
      renderer.drawText(fontId, suffixX, wordY, word + boldLen, true, currentStyle, baseDir, tracking);
    } else {
      renderer.drawText(fontId, drawX, wordY, word, true, currentStyle, baseDir, tracking);
    }

    // Horizontal ruby text rendering
    if (hasRubyText && i < rubyTexts.size() && !rubyTexts[i].empty() &&
        (wordStyle(i) & EpdFontFamily::RUBY_CONTINUE) == 0) {
      const int rubyY = wordY - ascender;
      renderer.drawText(fontId, rubies[i].x, rubyY, rubies[i].text.c_str(), true, EpdFontFamily::SUP, rubies[i].baseDir,
                        tracking);
    }

    if (scanning) {
      continue;
    }

    if (EpdFontFamily::hasTextDecoration(currentStyle)) {
      int lineStartX = drawX;
      int lineWidth = renderer.getTextAdvanceX(fontId, word, currentStyle, tracking, baseDir,
                                               GfxRenderer::TextMeasureMode::Rendered);
      // SUP/SUB glyphs are rendered at 50% scale; halve the underline to match (#2255).
      if ((currentStyle & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0) {
        lineWidth = (lineWidth + 1) / 2;
      }

      // Do not decorate the synthetic em-space used for paragraph indentation.
      if (wordTextLen(i) >= 3 && static_cast<uint8_t>(word[0]) == 0xE2 && static_cast<uint8_t>(word[1]) == 0x80 &&
          static_cast<uint8_t>(word[2]) == 0x83) {
        const char* visibleText = word + 3;
        lineStartX += renderer.getTextAdvanceX(fontId, "\xe2\x80\x83", currentStyle, tracking, baseDir,
                                               GfxRenderer::TextMeasureMode::Rendered);
        lineWidth = renderer.getTextAdvanceX(fontId, visibleText, currentStyle, tracking, baseDir,
                                             GfxRenderer::TextMeasureMode::Rendered);
      }

      for (auto& line : decorationLines) {
        if ((currentStyle & line.style) == 0) {
          flushDecoration(line);
          continue;
        }

        const int lineY = wordY + line.yOffset;
        if (line.active() && line.yPos != lineY) {
          flushDecoration(line);
        }
        if (!line.active()) {
          line.startX = lineStartX;
          line.yPos = lineY;
        }
        line.endX = lineStartX + lineWidth;
      }
    } else {
      flushDecorations();
    }
  }
  flushDecorations();
}


void TextBlock::renderVertical(const GfxRenderer& renderer, const int fontId, const int colLeft, const int topY,
                               const int cellWidth) const {
  if (!isValid) {
    LOG_ERR("TXB", "Vertical render skipped: invalid block");
    return;
  }
  const int8_t tracking = blockStyle.characterSpacing;
  const bool scanning = renderer.isFontCacheScanning();
  const int ascender = renderer.getFontAscenderSize(fontId);
  const bool hasRubyText = hasRuby();

  for (uint16_t i = 0; i < numWords; i++) {
    const char* word = wordText(i);
#ifdef SAMOS_PRODUCT
    // Same display-layer Simplified/Traditional conversion as render():
    // equal-length in-place substitution, layout untouched.
    static char convertedWord[512];
    if (zh_convert_get_mode() != ZH_CONVERT_OFF) {
      const size_t wordLen = wordTextLen(i);
      if (wordLen > 0 && wordLen < sizeof(convertedWord)) {
        memcpy(convertedWord, word, wordLen + 1);
        zh_convert_utf8_inplace(convertedWord, wordLen, zh_convert_get_mode());
        word = convertedWord;
      }
    }
#endif
    const EpdFontFamily::Style style = wordStyle(i);
    const int wordTop = topY + xposArr[i];
    const uint8_t boundary = focusBoundary(i);

    // Classify the token: an ASCII letter/digit run rotates as one piece so
    // it fits the advance layout reserved; everything else stacks upright
    // codepoint by codepoint (CJK tokens are already per-character, with
    // closing punctuation glued on).
    int codepoints = 0;
    bool rotatedRun = true;
    bool hasAlnum = false;
    {
      const auto* ptr = reinterpret_cast<const unsigned char*>(word);
      uint32_t cp = 0;
      while ((cp = utf8NextCodepoint(&ptr)) != 0) {
        codepoints++;
        if (vertical_text::isAsciiAlnum(cp)) hasAlnum = true;
        if (!vertical_text::isRotatedRunCodepoint(cp)) rotatedRun = false;
      }
    }
    rotatedRun = rotatedRun && hasAlnum && codepoints > 1;

    if (rotatedRun && !scanning) {
      const int advance = renderer.getTextAdvanceX(fontId, word, style, tracking);
      // drawTextRotated90CW advances upward from its y; anchor the run's end
      // at wordTop+advance so it occupies exactly its reserved column span.
      const int rotX = colLeft + (cellWidth - ascender) / 2 - ascender / 6;
      renderer.drawTextRotated90CW(fontId, rotX, wordTop + advance, word, true, style);
    } else {
      // Upright stack. Each codepoint centres in the column and advances by
      // its own advance, matching the layout positions word by word.
      int cursorY = wordTop;
      const auto* ptr = reinterpret_cast<const unsigned char*>(word);
      const auto* const wordStart = ptr;
      uint32_t cp = 0;
      while (true) {
        const auto* const cpStart = ptr;
        cp = utf8NextCodepoint(&ptr);
        if (cp == 0) break;
        const size_t cpBytes = static_cast<size_t>(ptr - cpStart);
        char glyph[8];
        if (cpBytes >= sizeof(glyph)) continue;
        memcpy(glyph, cpStart, cpBytes);
        glyph[cpBytes] = '\0';

        EpdFontFamily::Style glyphStyle = style;
        if (boundary > 0 && static_cast<size_t>(cpStart - wordStart) < boundary) {
          glyphStyle = static_cast<EpdFontFamily::Style>(glyphStyle | EpdFontFamily::BOLD);
        }
        const int advance = renderer.getTextAdvanceX(fontId, glyph, glyphStyle, tracking);
        if (cp == ' ' || cp == 0x3000 || cp == 0x00A0) {
          cursorY += advance;
          continue;
        }
        const auto kind = vertical_text::classify(cp);
        // Paired brackets are drawn as their counterpart (see
        // vertical_text::rotatedCounterpart): the rotated path turns them
        // the wrong way, so the counterpart is what lands as the correct
        // vertical form. Every counterpart is a BMP CJK/fullwidth
        // codepoint, hence the fixed 3-byte encoding. The substitution
        // also applies while scanning, so the font cache records the
        // glyph that will actually be drawn, not the original.
        char drawGlyph[8];
        memcpy(drawGlyph, glyph, cpBytes + 1);
        if (kind == vertical_text::GlyphKind::RotatedBracket) {
          const uint32_t drawCp = vertical_text::rotatedCounterpart(cp);
          if (drawCp != cp) {
            drawGlyph[0] = static_cast<char>(0xE0 | (drawCp >> 12));
            drawGlyph[1] = static_cast<char>(0x80 | ((drawCp >> 6) & 0x3F));
            drawGlyph[2] = static_cast<char>(0x80 | (drawCp & 0x3F));
            drawGlyph[3] = '\0';
          }
        }
        if (kind == vertical_text::GlyphKind::RotatedBracket && !scanning) {
          // Same anchor compensation as the rotated Latin run above: the
          // rotated glyph's em box sits ascender/6 right of the column
          // centre without it, because ascender exceeds the em advance.
          const int rotX = colLeft + (cellWidth - ascender) / 2 - ascender / 6;
          renderer.drawTextRotated90CW(fontId, rotX, cursorY + advance, drawGlyph, true, glyphStyle);
        } else {
          // Upright glyphs centre by their advance. Sentence punctuation
          // needs no extra nudge: Traditional Chinese faces already centre
          // that ink in its em box (see vertical_text::classify).
          int glyphX = colLeft + (cellWidth - advance) / 2;
          const int glyphY = cursorY;
          if ((glyphStyle & EpdFontFamily::SUP) != 0) {
            glyphX += ascender / 4;
          } else if ((glyphStyle & EpdFontFamily::SUB) != 0) {
            glyphX -= ascender / 4;
          }
          renderer.drawText(fontId, glyphX, glyphY, drawGlyph, true, glyphStyle, BidiUtils::BidiBaseDir::AUTO,
                            tracking);
        }
        cursorY += advance;
      }
    }

    if (scanning) continue;

    // Decorations run along the column: underline on the left (the vertical
    // 專名號 side), strikethrough through the centre.
    if (EpdFontFamily::hasTextDecoration(style)) {
      const int span = renderer.getTextAdvanceX(fontId, word, style, tracking);
      if (span > 0) {
        if ((style & EpdFontFamily::UNDERLINE) != 0) {
          renderer.drawLine(colLeft + 1, wordTop, colLeft + 1, wordTop + span - 1, 2, true);
        }
        if ((style & EpdFontFamily::STRIKETHROUGH) != 0) {
          const int midX = colLeft + cellWidth / 2;
          renderer.drawLine(midX, wordTop, midX, wordTop + span - 1, 2, true);
        }
      }
    }

    // Ruby sits in the strip layout reserved to the right of the column,
    // stacked top-to-bottom at half size.
    if (hasRubyText && i < rubyTexts.size() && !rubyTexts[i].empty() &&
        (style & EpdFontFamily::RUBY_CONTINUE) == 0) {
      const int rubyX = colLeft + cellWidth - ascender / 8;
      int rubyY = wordTop;
      const auto* ptr = reinterpret_cast<const unsigned char*>(rubyTexts[i].c_str());
      uint32_t cp = 0;
      while (true) {
        const auto* const cpStart = ptr;
        cp = utf8NextCodepoint(&ptr);
        if (cp == 0) break;
        const size_t cpBytes = static_cast<size_t>(ptr - cpStart);
        char glyph[8];
        if (cpBytes >= sizeof(glyph)) continue;
        memcpy(glyph, cpStart, cpBytes);
        glyph[cpBytes] = '\0';
        renderer.drawText(fontId, rubyX, rubyY, glyph, true, EpdFontFamily::SUP, BidiUtils::BidiBaseDir::AUTO,
                          tracking);
        rubyY += renderer.getTextAdvanceX(fontId, glyph, EpdFontFamily::SUP, tracking);
      }
    }
  }
}

bool TextBlock::serialize(HalFile& file) const {
  if (!isValid) {
    LOG_ERR("TXB", "Serialization failed: invalid block");
    return false;
  }

  // Word data: scalars, then the arena verbatim -- its in-memory layout is
  // exactly the on-disk layout (see TextBlock.h), so one write covers all
  // per-word arrays and the text blob.
  serialization::writePod(file, numWords);
  serialization::writePod(file, static_cast<uint8_t>(focusPresent ? 1 : 0));
  serialization::writePod(file, textBytes);
  if (numWords > 0) {
    const size_t size = arenaSize(numWords, focusPresent, textBytes);
    if (file.write(arena.get(), size) != size) {
      LOG_ERR("TXB", "Serialization failed: arena write (%u bytes)", static_cast<uint32_t>(size));
      return false;
    }
  }

  // Ruby text data
  for (size_t i = 0; i < numWords; i++) {
    serialization::writeString(file, (i < rubyTexts.size()) ? rubyTexts[i] : std::string());
  }

  // Style (alignment + margins/padding/indent)
  serialization::writePod(file, blockStyle.alignment);
  serialization::writePod(file, blockStyle.textAlignDefined);
  serialization::writePod(file, blockStyle.marginTop);
  serialization::writePod(file, blockStyle.marginBottom);
  serialization::writePod(file, blockStyle.marginLeft);
  serialization::writePod(file, blockStyle.marginRight);
  serialization::writePod(file, blockStyle.paddingTop);
  serialization::writePod(file, blockStyle.paddingBottom);
  serialization::writePod(file, blockStyle.paddingLeft);
  serialization::writePod(file, blockStyle.paddingRight);
  serialization::writePod(file, blockStyle.textIndent);
  serialization::writePod(file, blockStyle.textIndentDefined);
  serialization::writePod(file, blockStyle.isRtl);
  serialization::writePod(file, blockStyle.directionDefined);
  serialization::writePod(file, blockStyle.characterSpacing);

  return true;
}

std::unique_ptr<TextBlock> TextBlock::deserialize(HalFile& file) {
  uint16_t wc = 0;
  uint8_t hasFocus = 0;
  uint16_t textBytes = 0;
  if (!serialization::readPod(file, wc) || !serialization::readPod(file, hasFocus) ||
      !serialization::readPod(file, textBytes)) {
    LOG_ERR("TXB", "Deserialization failed: truncated header");
    return nullptr;
  }

  // Sanity checks: cap the arena allocation and reject impossible geometry
  // (every word carries at least its NUL terminator).
  if (wc > 10000) {
    LOG_ERR("TXB", "Deserialization failed: word count %u exceeds maximum", wc);
    return nullptr;
  }
  if ((wc == 0 && textBytes != 0) || (wc > 0 && textBytes < wc)) {
    LOG_ERR("TXB", "Deserialization failed: bad text size %u for %u words", textBytes, wc);
    return nullptr;
  }

  // Construct here because the deserialization-only constructor is private.
  auto block = std::unique_ptr<TextBlock>(new (std::nothrow) TextBlock());
  if (!block) {
    LOG_ERR("TXB", "OOM: TextBlock");
    return nullptr;
  }
  block->numWords = wc;
  block->textBytes = textBytes;
  block->focusPresent = hasFocus != 0;

  if (wc > 0) {
    const size_t size = arenaSize(wc, block->focusPresent, textBytes);
    block->arena = makeUniqueNoThrow<uint8_t[]>(size);
    if (!block->arena) {
      LOG_ERR("TXB", "OOM: arena %u bytes", static_cast<uint32_t>(size));
      return nullptr;
    }
    if (file.read(block->arena.get(), size) != size) {
      LOG_ERR("TXB", "Deserialization failed: arena read (%u bytes)", static_cast<uint32_t>(size));
      return nullptr;
    }
    block->bindArenaPointers();

    // Validate offsets before anything dereferences wordText(): offset 0 first,
    // strictly increasing, in bounds, and every word NUL-terminated (word i ends
    // at the byte before offset i+1; the last word at the last text byte).
    const uint16_t* textOff = block->textOffArr;
    const char* text = block->textArr;
    if (textOff[0] != 0 || text[textBytes - 1] != '\0') {
      LOG_ERR("TXB", "Deserialization failed: corrupt text layout");
      return nullptr;
    }
    for (uint16_t i = 1; i < wc; i++) {
      if (textOff[i] <= textOff[i - 1] || textOff[i] >= textBytes || text[textOff[i] - 1] != '\0') {
        LOG_ERR("TXB", "Deserialization failed: corrupt word offset %u", i);
        return nullptr;
      }
    }
  }

  // Ruby text data. Ruby is a CJK feature, so for nearly every book every entry here
  // is the empty string. Materializing the vector regardless costs wordCount * 24 bytes
  // (sizeof(std::string)) plus a heap block per line, held for as long as the page is
  // resident -- several KB of DRAM on a full page, none of it ever read. An empty
  // rubyTexts is already the "no ruby" representation: hasRuby() reports false and every
  // other reader is guarded by `i < rubyTexts.size()`, so allocate lazily and only once a
  // non-empty annotation actually shows up.
  //
  // `scratch` is reused across words: readString() resizes it to the incoming length and
  // overwrites every byte, so a moved-from value carries nothing into the next iteration.
  // Buffered reader for the ruby region: one length-prefixed string per
  // word, almost always empty, so the naive per-word readString is one
  // 4-byte SD read (plus position/size probes) per CJK character -- several
  // hundred small reads to load one page. Refilling a stack buffer cuts
  // that to a handful of reads per page with no format change.
  struct BufferedReader {
    HalFile& file;
    uint8_t buffer[256];
    size_t pos = 0;
    size_t len = 0;
    // Bytes guaranteed to belong to the ruby region that have not been
    // pulled from the file yet: every word contributes its 4-byte length,
    // and each validated string length adds its payload. Capping refills
    // at this budget means the reader never over-reads into the BlockStyle
    // that follows, so no seek-back is needed when it finishes.
    size_t budget;
    bool readExact(uint8_t* dst, size_t count) {
      while (count > 0) {
        if (pos >= len) {
          if (budget == 0) return false;
          const int got = file.read(buffer, std::min(sizeof(buffer), budget));
          if (got <= 0) return false;
          budget -= static_cast<size_t>(got);
          pos = 0;
          len = static_cast<size_t>(got);
        }
        const size_t take = std::min(count, len - pos);
        memcpy(dst, buffer + pos, take);
        pos += take;
        dst += take;
        count -= take;
      }
      return true;
    }
  };
  BufferedReader rubyReader{file, {}, 0, 0, static_cast<size_t>(wc) * sizeof(uint32_t)};
  const auto readRubyString = [&rubyReader](std::string& out) {
    uint32_t len = 0;
    if (!rubyReader.readExact(reinterpret_cast<uint8_t*>(&len), sizeof(len)) ||
        len > serialization::MAX_TEXT_BYTES) {
      return false;
    }
    rubyReader.budget += len;
    out.resize(len);
    return len == 0 || rubyReader.readExact(reinterpret_cast<uint8_t*>(out.data()), len);
  };
  std::string scratch;
  for (uint16_t i = 0; i < wc; i++) {
    if (!readRubyString(scratch)) {
      LOG_ERR("TXB", "Deserialization failed: truncated or oversized ruby text");
      return nullptr;
    }
    if (scratch.empty()) continue;
    if (block->rubyTexts.empty()) {
      block->rubyTexts.resize(wc);
    }
    block->rubyTexts[i] = std::move(scratch);
  }

  // Style (alignment + margins/padding/indent)
  BlockStyle& blockStyle = block->blockStyle;
  if (!serialization::readPod(file, blockStyle.alignment) ||
      !serialization::readPod(file, blockStyle.textAlignDefined) ||
      !serialization::readPod(file, blockStyle.marginTop) || !serialization::readPod(file, blockStyle.marginBottom) ||
      !serialization::readPod(file, blockStyle.marginLeft) || !serialization::readPod(file, blockStyle.marginRight) ||
      !serialization::readPod(file, blockStyle.paddingTop) || !serialization::readPod(file, blockStyle.paddingBottom) ||
      !serialization::readPod(file, blockStyle.paddingLeft) || !serialization::readPod(file, blockStyle.paddingRight) ||
      !serialization::readPod(file, blockStyle.textIndent) ||
      !serialization::readPod(file, blockStyle.textIndentDefined) || !serialization::readPod(file, blockStyle.isRtl) ||
      !serialization::readPod(file, blockStyle.directionDefined) ||
      !serialization::readPod(file, blockStyle.characterSpacing)) {
    LOG_ERR("TXB", "Deserialization failed: truncated block style");
    return nullptr;
  }

  return block;
}
