#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <string>

#include "TxtEncoding.h"

TEST(TxtEncoding, DetectsAsciiUtf8GbkAndGb18030) {
  using txt_encoding::Encoding;

  const uint8_t ascii[] = {'T', 'X', 'T'};
  const uint8_t utf8[] = {0xE4, 0xB8, 0xAD, 0xE6, 0x96, 0x87};  // 中文
  const uint8_t gbk[] = {0xD6, 0xD0, 0xCE, 0xC4};               // 中文
  const uint8_t gbkWithTrailingLead[] = {0xD6, 0xD0, 0xCE};
  const uint8_t gb18030[] = {0x81, 0x30, 0x81, 0x30};

  EXPECT_EQ(txt_encoding::detect(ascii, sizeof(ascii), true), Encoding::Unknown);
  EXPECT_EQ(txt_encoding::detect(utf8, sizeof(utf8), true), Encoding::Utf8);
  EXPECT_EQ(txt_encoding::detect(gbk, sizeof(gbk), true), Encoding::Gbk);
  EXPECT_EQ(txt_encoding::detect(gbkWithTrailingLead, sizeof(gbkWithTrailingLead), false), Encoding::Gbk);
  EXPECT_EQ(txt_encoding::detect(gb18030, sizeof(gb18030), true), Encoding::Gb18030);
}

TEST(TxtEncoding, DefersDetectionWhenAChunkEndsWithOnlyAMultibyteLead) {
  using txt_encoding::Encoding;

  std::array<uint8_t, 8192> utf8Boundary{};
  utf8Boundary.fill('A');
  utf8Boundary.back() = 0xE4;
  EXPECT_EQ(txt_encoding::detect(utf8Boundary.data(), utf8Boundary.size(), false), Encoding::Unknown);

  const uint8_t utf8[] = {0xE4, 0xB8, 0xAD};
  EXPECT_EQ(txt_encoding::detect(utf8, sizeof(utf8), false), Encoding::Utf8);

  std::array<uint8_t, 8192> gbkBoundary{};
  gbkBoundary.fill('A');
  gbkBoundary.back() = 0xD6;
  EXPECT_EQ(txt_encoding::detect(gbkBoundary.data(), gbkBoundary.size(), false), Encoding::Unknown);

  const uint8_t gbk[] = {0xD6, 0xD0};
  EXPECT_EQ(txt_encoding::detect(gbk, sizeof(gbk), false), Encoding::Gbk);
}

TEST(TxtEncoding, TranscodesInPlaceAndPreservesRawOffsets) {
  std::array<uint8_t, 64> buffer{};
  const uint8_t source[] = {0xB1, 0xBE, 0xCA, 0xE9, 0xD3, 0xC9, 'T', 'X', 'T'};  // 本书由TXT
  std::memcpy(buffer.data(), source, sizeof(source));

  const auto result = txt_encoding::transcodeGbkInPlace(buffer.data(), sizeof(source), buffer.size(), true);
  EXPECT_EQ(result.rawLength, sizeof(source));
  EXPECT_EQ(result.utf8Length, std::strlen("本书由TXT"));
  EXPECT_EQ(std::string(reinterpret_cast<char*>(buffer.data()), result.utf8Length), "本书由TXT");
  EXPECT_EQ(txt_encoding::gbkSourceLength(buffer.data(), result.utf8Length), sizeof(source));
}

TEST(TxtEncoding, DefersATrailingLeadByteToTheNextChunk) {
  std::array<uint8_t, 32> buffer{0xD6, 0xD0, 0xCE};
  const auto result = txt_encoding::transcodeGbkInPlace(buffer.data(), 3, buffer.size(), false);

  EXPECT_EQ(result.rawLength, 2U);
  EXPECT_EQ(std::string(reinterpret_cast<char*>(buffer.data()), result.utf8Length), "中");
  EXPECT_EQ(txt_encoding::gbkSourceLength(buffer.data(), result.utf8Length), 2U);
}

TEST(TxtEncoding, HandlesGbkCharactersWithTwoByteUtf8Output) {
  std::array<uint8_t, 16> buffer{0xA1, 0xA4, 'A'};  // ·A
  const auto result = txt_encoding::transcodeGbkInPlace(buffer.data(), 3, buffer.size(), true);

  EXPECT_EQ(result.rawLength, 3U);
  EXPECT_EQ(result.utf8Length, std::strlen("·A"));
  EXPECT_EQ(std::string(reinterpret_cast<char*>(buffer.data()), result.utf8Length), "·A");
  EXPECT_EQ(txt_encoding::gbkSourceLength(buffer.data(), result.utf8Length), 3U);
}

TEST(TxtEncoding, FitsTheMaximumGbkSourceChunkInTheSharedBuffer) {
  constexpr size_t rawLength = 8192 * 2 / 5;
  std::array<uint8_t, 8193> buffer{};
  for (size_t i = 0; i < rawLength; i += 2) {
    buffer[i] = 0xD6;
    buffer[i + 1] = 0xD0;
  }

  const auto result = txt_encoding::transcodeGbkInPlace(buffer.data(), rawLength, buffer.size(), false);
  EXPECT_EQ(result.rawLength, rawLength);
  EXPECT_EQ(result.utf8Length, rawLength / 2 * 3);
  EXPECT_EQ(txt_encoding::gbkSourceLength(buffer.data(), result.utf8Length), rawLength);
}

// SamOS stage 4: Big5 / UTF-16 / GB18030.
TEST(TxtEncoding, DetectsBig5AndGbkParagraphs) {
  using txt_encoding::Encoding;
  // 第一章 開始\n這是一個繁體中文的故事，頭髮和乾杯，裡面看書。\n (Big5)
  const uint8_t big5[] = {0xB2, 0xC4, 0xA4, 0x40, 0xB3, 0xB9, 0x20, 0xB6, 0x7D, 0xA9, 0x6C, 0x0A, 0xB3, 0x6F, 0xAC,
                          0x4F, 0xA4, 0x40, 0xAD, 0xD3, 0xC1, 0x63, 0xC5, 0xE9, 0xA4, 0xA4, 0xA4, 0xE5, 0xAA, 0xBA,
                          0xAC, 0x47, 0xA8, 0xC6, 0xA1, 0x41, 0xC0, 0x59, 0xBE, 0x76, 0xA9, 0x4D, 0xB0, 0xAE, 0xAA,
                          0x4D, 0xA1, 0x41, 0xB8, 0xCC, 0xAD, 0xB1, 0xAC, 0xDD, 0xAE, 0xD1, 0xA1, 0x43, 0x0A};
  // 第一章 开始\n这是一个简体中文的故事，头发和干杯，里面看书。\n (GBK)
  const uint8_t gbk[] = {0xB5, 0xDA, 0xD2, 0xBB, 0xD5, 0xC2, 0x20, 0xBF, 0xAA, 0xCA, 0xBC, 0x0A, 0xD5, 0xE2, 0xCA,
                         0xC7, 0xD2, 0xBB, 0xB8, 0xF6, 0xBC, 0xF2, 0xCC, 0xE5, 0xD6, 0xD0, 0xCE, 0xC4, 0xB5, 0xC4,
                         0xB9, 0xCA, 0xCA, 0xC2, 0xA3, 0xAC, 0xCD, 0xB7, 0xB7, 0xA2, 0xBA, 0xCD, 0xB8, 0xC9, 0xB1,
                         0xAD, 0xA3, 0xAC, 0xC0, 0xEF, 0xC3, 0xE6, 0xBF, 0xB4, 0xCA, 0xE9, 0xA1, 0xA3, 0x0A};
  EXPECT_EQ(txt_encoding::detect(big5, sizeof(big5), true), Encoding::Big5);
  EXPECT_EQ(txt_encoding::detect(gbk, sizeof(gbk), true), Encoding::Gbk);

  std::array<uint8_t, 256> buffer{};
  std::memcpy(buffer.data(), big5, sizeof(big5));
  const auto result = txt_encoding::transcodeInPlace(Encoding::Big5, buffer.data(), sizeof(big5), buffer.size(), true);
  EXPECT_EQ(result.rawLength, sizeof(big5));
  EXPECT_EQ(std::string(reinterpret_cast<char*>(buffer.data()), result.utf8Length),
            "第一章 開始\n這是一個繁體中文的故事，頭髮和乾杯，裡面看書。\n");
}

TEST(TxtEncoding, DetectsAndTranscodesUtf16) {
  using txt_encoding::Encoding;
  const uint8_t leBom[] = {0xFF, 0xFE, 0x2C, 0x7B, 0x00, 0x4E};
  const uint8_t beBom[] = {0xFE, 0xFF, 0x7B, 0x2C, 0x4E, 0x00};
  EXPECT_EQ(txt_encoding::detect(leBom, sizeof(leBom), true), Encoding::Utf16Le);
  EXPECT_EQ(txt_encoding::detect(beBom, sizeof(beBom), true), Encoding::Utf16Be);

  // 第一章 開始\n這是 UTF-16 的故事。\n without BOM, both endiannesses.
  const uint8_t le[] = {0x2C, 0x7B, 0x00, 0x4E, 0xE0, 0x7A, 0x20, 0x00, 0x8B, 0x95, 0xCB, 0x59, 0x0A, 0x00, 0x19,
                        0x90, 0x2F, 0x66, 0x20, 0x00, 0x55, 0x00, 0x54, 0x00, 0x46, 0x00, 0x2D, 0x00, 0x31, 0x00,
                        0x36, 0x00, 0x20, 0x00, 0x84, 0x76, 0x45, 0x65, 0x8B, 0x4E, 0x02, 0x30, 0x0A, 0x00};
  const uint8_t be[] = {0x7B, 0x2C, 0x4E, 0x00, 0x7A, 0xE0, 0x00, 0x20, 0x95, 0x8B, 0x59, 0xCB, 0x00, 0x0A, 0x90,
                        0x19, 0x66, 0x2F, 0x00, 0x20, 0x00, 0x55, 0x00, 0x54, 0x00, 0x46, 0x00, 0x2D, 0x00, 0x31,
                        0x00, 0x36, 0x00, 0x20, 0x00, 0x76, 0x84, 0x65, 0x45, 0x4E, 0x8B, 0x30, 0x02, 0x00, 0x0A};
  EXPECT_EQ(txt_encoding::detect(le, sizeof(le), true), Encoding::Utf16Le);
  EXPECT_EQ(txt_encoding::detect(be, sizeof(be), true), Encoding::Utf16Be);

  std::array<uint8_t, 256> buffer{};
  std::memcpy(buffer.data(), le, sizeof(le));
  const auto result = txt_encoding::transcodeInPlace(Encoding::Utf16Le, buffer.data(), sizeof(le), buffer.size(), true);
  EXPECT_EQ(std::string(reinterpret_cast<char*>(buffer.data()), result.utf8Length),
            "第一章 開始\n這是 UTF-16 的故事。\n");

  // Surrogate pair U+10000.
  const uint8_t astral[] = {0x00, 0xD8, 0x00, 0xDC};
  const auto decoded = txt_encoding::decodeOne(Encoding::Utf16Le, astral, sizeof(astral), true);
  EXPECT_TRUE(decoded.valid);
  EXPECT_EQ(decoded.codepoint, 0x10000U);
  EXPECT_EQ(decoded.consumed, 4U);
}

TEST(TxtEncoding, DetectsAndTranscodesGb18030) {
  using txt_encoding::Encoding;
  const uint8_t gb18030[] = {0x81, 0x30, 0x81, 0x30};  // U+0080
  EXPECT_EQ(txt_encoding::detect(gb18030, sizeof(gb18030), true), Encoding::Gb18030);
  const auto decoded = txt_encoding::decodeOne(Encoding::Gb18030, gb18030, sizeof(gb18030), true);
  EXPECT_TRUE(decoded.valid);
  EXPECT_EQ(decoded.codepoint, 0x80U);
  EXPECT_EQ(decoded.consumed, 4U);

  const uint8_t astral[] = {0x90, 0x30, 0x81, 0x30, 0x95, 0x32, 0x82, 0x36};  // U+10000 U+20000
  std::array<uint8_t, 64> buffer{};
  std::memcpy(buffer.data(), astral, sizeof(astral));
  const auto result =
      txt_encoding::transcodeInPlace(Encoding::Gb18030, buffer.data(), sizeof(astral), buffer.size(), true);
  EXPECT_EQ(result.rawLength, sizeof(astral));
  EXPECT_EQ(result.utf8Length, 8U);
}
