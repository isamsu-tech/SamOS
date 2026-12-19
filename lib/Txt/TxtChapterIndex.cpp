#include "TxtChapterIndex.h"

#include <array>
#include <cctype>

namespace txt_chapter_index {
namespace {

bool isAsciiSpace(const char value) {
  return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\f' || value == '\v';
}

// UTF-8 space/ignorable sequences Chinese TXT files actually use for
// indentation and spacing: ideographic space U+3000 (the usual two-char
// paragraph indent, also found before headings), NBSP U+00A0, the
// U+2000..U+200A spaces, zero-width space U+200B and BOM/ZWNBSP U+FEFF.
// v2.4 only skipped ASCII space, so "　　第一章" (full-width indent)
// never matched and the chapter list came up empty.
constexpr std::array<std::string_view, 6> UTF8_SPACES = {
    "\xE3\x80\x80",  // U+3000
    "\xC2\xA0",      // U+00A0
    "\xE2\x80\x8B",  // U+200B
    "\xEF\xBB\xBF",  // U+FEFF
    "\xE2\x80\xAF",  // U+202F
    "\xE2\x81\x9F",  // U+205F
};

bool consumeUtf8Space(std::string_view text, size_t& pos) {
  if (pos >= text.size()) return false;
  if (isAsciiSpace(text[pos])) {
    ++pos;
    return true;
  }
  // U+2000..U+200A encode as E2 80 80..8A.
  if (pos + 2 < text.size() && static_cast<unsigned char>(text[pos]) == 0xE2 &&
      static_cast<unsigned char>(text[pos + 1]) == 0x80) {
    const auto third = static_cast<unsigned char>(text[pos + 2]);
    if (third >= 0x80 && third <= 0x8A) {
      pos += 3;
      return true;
    }
  }
  for (const auto space : UTF8_SPACES) {
    if (text.compare(pos, space.size(), space) == 0) {
      pos += space.size();
      return true;
    }
  }
  return false;
}

void skipSpaces(const std::string_view text, size_t& pos) {
  while (consumeUtf8Space(text, pos)) {
  }
}

std::string_view trim(std::string_view line) {
  size_t pos = 0;
  skipSpaces(line, pos);
  line.remove_prefix(pos);
  while (!line.empty()) {
    if (isAsciiSpace(line.back())) {
      line.remove_suffix(1);
      continue;
    }
    bool stripped = false;
    for (const auto space : UTF8_SPACES) {
      if (line.size() >= space.size() &&
          line.compare(line.size() - space.size(), space.size(), space) == 0) {
        line.remove_suffix(space.size());
        stripped = true;
        break;
      }
    }
    if (!stripped) break;
  }
  return line;
}

bool consume(std::string_view text, size_t& pos, const std::string_view token) {
  if (text.compare(pos, token.size(), token) != 0) return false;
  pos += token.size();
  return true;
}

// ASCII or full-width (U+FF10..U+FF19, EF BC 90..99) digit.
bool consumeDigit(std::string_view text, size_t& pos) {
  if (pos >= text.size()) return false;
  if (text[pos] >= '0' && text[pos] <= '9') {
    ++pos;
    return true;
  }
  if (pos + 2 < text.size() && static_cast<unsigned char>(text[pos]) == 0xEF &&
      static_cast<unsigned char>(text[pos + 1]) == 0xBC) {
    const auto third = static_cast<unsigned char>(text[pos + 2]);
    if (third >= 0x90 && third <= 0x99) {
      pos += 3;
      return true;
    }
  }
  return false;
}

bool isChineseHeading(const std::string_view title) {
  // Simplified + Traditional + formal (financial) numerals.
  constexpr std::array<std::string_view, 30> NUMERALS = {
      "零", "〇", "一", "二", "三", "四", "五", "六", "七", "八", "九", "十", "百", "千",
      "壹", "貳", "贰", "參", "叁", "肆", "伍", "陸", "陆", "柒", "捌", "玖", "拾", "佰", "仟", "卅"};
  constexpr std::array<std::string_view, 7> LARGE_NUMERALS = {"万", "萬", "亿", "億", "两", "兩", "廿"};
  constexpr std::array<std::string_view, 9> UNITS = {"章", "节", "節", "回", "卷", "部", "篇", "話", "话"};

  size_t pos = 0;
  // Optional opening bracket some TXT releases wrap headings in: 【第一章 …】
  for (const auto bracket : {"【", "[", "《", "（", "("}) {
    if (consume(title, pos, bracket)) break;
  }
  skipSpaces(title, pos);
  if (!consume(title, pos, "第")) return false;
  skipSpaces(title, pos);

  bool hasNumber = false;
  while (pos < title.size()) {
    if (consumeDigit(title, pos)) {
      hasNumber = true;
      continue;
    }
    bool matched = false;
    for (const auto numeral : NUMERALS) {
      if (consume(title, pos, numeral)) {
        matched = true;
        hasNumber = true;
        break;
      }
    }
    if (!matched) {
      for (const auto numeral : LARGE_NUMERALS) {
        if (consume(title, pos, numeral)) {
          matched = true;
          hasNumber = true;
          break;
        }
      }
    }
    if (!matched) break;
    skipSpaces(title, pos);  // "第 一 章" / full-width spaced numerals
  }
  if (!hasNumber) return false;
  skipSpaces(title, pos);
  for (const auto unit : UNITS) {
    if (title.compare(pos, unit.size(), unit) == 0) return true;
  }
  return false;
}

bool equalsAsciiCaseInsensitive(const std::string_view text, const std::string_view expected) {
  if (text.size() < expected.size()) return false;
  for (size_t i = 0; i < expected.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(text[i])) != expected[i]) return false;
  }
  return true;
}

bool isEnglishHeading(const std::string_view title) {
  constexpr std::array<std::string_view, 3> PREFIXES = {"chapter", "book", "part"};
  size_t pos = 0;
  for (const auto prefix : PREFIXES) {
    if (equalsAsciiCaseInsensitive(title, prefix) && title.size() > prefix.size() &&
        isAsciiSpace(title[prefix.size()])) {
      pos = prefix.size();
      break;
    }
  }
  if (pos == 0) return false;
  skipSpaces(title, pos);

  const size_t numberStart = pos;
  while (pos < title.size() && title[pos] >= '0' && title[pos] <= '9') ++pos;
  if (pos == numberStart) {
    while (pos < title.size()) {
      const char value = static_cast<char>(std::tolower(static_cast<unsigned char>(title[pos])));
      if (value != 'i' && value != 'v' && value != 'x' && value != 'l' && value != 'c' && value != 'd' &&
          value != 'm') {
        break;
      }
      ++pos;
    }
  }
  if (pos == numberStart) return false;
  if (pos == title.size() || isAsciiSpace(title[pos])) return true;
  return title[pos] == '.' || title[pos] == ':' || title[pos] == '-' || title.compare(pos, 3, "：") == 0 ||
         title.compare(pos, 3, "—") == 0;
}

}  // namespace

std::string_view chapterTitle(std::string_view line) {
  line = trim(line);
  if (line.empty() || line.size() >= TITLE_CAPACITY) return {};
  return isChineseHeading(line) || isEnglishHeading(line) ? line : std::string_view{};
}

std::string_view markdownTitle(std::string_view line, uint8_t& level) {
  level = 0;
  if (line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.remove_prefix(3);
  size_t indent = 0;
  while (indent < line.size() && line[indent] == ' ') ++indent;
  if (indent > 3) return {};
  line.remove_prefix(indent);
  size_t hashes = 0;
  while (hashes < line.size() && line[hashes] == '#') ++hashes;
  if (!hashes || hashes > 6 || hashes == line.size() || (line[hashes] != ' ' && line[hashes] != '\t')) return {};
  line = trim(line.substr(hashes));
  size_t end = line.size();
  while (end && line[end - 1] == '#') --end;
  if (end < line.size() && end && isAsciiSpace(line[end - 1])) line = trim(line.substr(0, end));
  if (line.empty()) return {};
  level = static_cast<uint8_t>(hashes);
  return line;
}

bool MarkdownHeadings::accept(std::string_view line) {
  if (line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.remove_prefix(3);
  size_t indent = 0;
  while (indent < line.size() && indent < 3 && line[indent] == ' ') ++indent;
  auto content = line.substr(indent);
  while (!content.empty() && isAsciiSpace(content.back())) content.remove_suffix(1);
  size_t run = 0;
  if (!content.empty() && (content[0] == '`' || content[0] == '~'))
    while (run < content.size() && content[run] == content[0]) ++run;
  if (fence_) {
    if (run >= fenceLength_ && content[0] == fence_ && run == content.size()) fence_ = 0;
    return false;
  }
  if (run >= 3) {
    fence_ = content[0];
    fenceLength_ = run;
    return false;
  }
  uint8_t level;
  return !markdownTitle(line, level).empty();
}

}  // namespace txt_chapter_index
