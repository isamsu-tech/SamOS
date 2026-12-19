#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "Epub/BookMetadataCache.h"
#include "TocHref.h"
#include "TocNavParser.h"
#include "TocNcxParser.h"

namespace {

std::vector<BookMetadataCache::Entry> parseNcx(const std::string& xml, const std::string& base = "OEBPS/") {
  BookMetadataCache cache;
  TocNcxParser parser(base, xml.size(), &cache);
  EXPECT_TRUE(parser.setup());
  EXPECT_EQ(parser.write(reinterpret_cast<const uint8_t*>(xml.data()), xml.size()), xml.size());
  return cache.entries;
}

std::vector<BookMetadataCache::Entry> parseNav(const std::string& xml, const std::string& base = "OEBPS/") {
  BookMetadataCache cache;
  TocNavParser parser(base, xml.size(), &cache);
  EXPECT_TRUE(parser.setup());
  EXPECT_EQ(parser.write(reinterpret_cast<const uint8_t*>(xml.data()), xml.size()), xml.size());
  return cache.entries;
}

TEST(TocNcxParser, NormalNestedOrderPreserved) {
  const auto entries = parseNcx(
      "<ncx><navMap>"
      "<navPoint><navLabel><text>Book</text></navLabel><content src=\"cover.xhtml\"/>"
      "<navPoint><navLabel><text>Ch1</text></navLabel><content src=\"ch1.xhtml#a1\"/></navPoint>"
      "<navPoint><navLabel><text>Ch2</text></navLabel><content src=\"ch2.xhtml\"/></navPoint>"
      "</navPoint></navMap></ncx>");
  ASSERT_EQ(entries.size(), 3u);
  EXPECT_EQ(entries[0].title, "Book");
  EXPECT_EQ(entries[0].level, 1);
  EXPECT_EQ(entries[1].title, "Ch1");
  EXPECT_EQ(entries[1].href, "OEBPS/ch1.xhtml");
  EXPECT_EQ(entries[1].anchor, "a1");
  EXPECT_EQ(entries[1].level, 2);
  EXPECT_EQ(entries[2].title, "Ch2");
}

TEST(TocNcxParser, ContentBeforeLabelAndSpanLabel) {
  // content before navLabel, and a label wrapped in <span> instead of
  // <text>: both dropped the chapter in the old state machine.
  const auto entries = parseNcx(
      "<ncx><navMap>"
      "<navPoint><content src=\"./ch2.xhtml\"/><navLabel><span>Chapter 2</span></navLabel></navPoint>"
      "</navMap></ncx>");
  ASSERT_EQ(entries.size(), 1u);
  EXPECT_EQ(entries[0].title, "Chapter 2");
  EXPECT_EQ(entries[0].href, "OEBPS/ch2.xhtml");
}

TEST(TocNcxParser, NestedBeforeParentLabelKeepsBoth) {
  const auto entries = parseNcx(
      "<ncx><navMap><navPoint>"
      "<navPoint><navLabel><text>Child</text></navLabel><content src=\"c.xhtml\"/></navPoint>"
      "<navLabel><text>Parent</text></navLabel><content src=\"p.xhtml\"/>"
      "</navPoint></navMap></ncx>");
  ASSERT_EQ(entries.size(), 2u);
  EXPECT_EQ(entries[0].title, "Child");
  EXPECT_EQ(entries[1].title, "Parent");
  EXPECT_EQ(entries[1].href, "OEBPS/p.xhtml");
}

TEST(TocNcxParser, NamespacedAndMissingLabel) {
  const auto entries = parseNcx(
      "<ncx:ncx><ncx:navMap>"
      "<ncx:navPoint><ncx:content src=\"Text/ch9.xhtml\"/></ncx:navPoint>"
      "</ncx:navMap></ncx:ncx>",
      "OEBPS/ncx/");
  ASSERT_EQ(entries.size(), 1u);
  EXPECT_EQ(entries[0].title, "ch9");  // file-stem fallback, entry not dropped
  EXPECT_EQ(entries[0].href, "OEBPS/ncx/Text/ch9.xhtml");
}

TEST(TocNavParser, SpanTitleAndNestedList) {
  const auto entries = parseNav(
      "<html><body><nav epub:type=\"toc\"><ol>"
      "<li><a href=\"ch1.xhtml\"><span>Chapter 1</span></a></li>"
      "<li><span>Part I</span><ol><li><a href=\"./ch2.xhtml#s2\">Chapter 2</a></li></ol></li>"
      "</ol></nav></body></html>");
  ASSERT_EQ(entries.size(), 3u);
  EXPECT_EQ(entries[0].title, "Chapter 1");
  EXPECT_EQ(entries[0].href, "OEBPS/ch1.xhtml");
  EXPECT_EQ(entries[1].title, "Part I");  // heading-only entry kept
  EXPECT_TRUE(entries[1].href.empty());
  EXPECT_EQ(entries[2].title, "Chapter 2");
  EXPECT_EQ(entries[2].href, "OEBPS/ch2.xhtml");
  EXPECT_EQ(entries[2].anchor, "s2");
  EXPECT_EQ(entries[2].level, 2);
}

TEST(TocNavParser, TypeTokenListAndLandmarksSkipped) {
  const auto entries = parseNav(
      "<html><body>"
      "<nav epub:type=\"landmarks\"><ol><li><a href=\"cover.xhtml\">Cover</a></li></ol></nav>"
      "<nav epub:type=\"toc landmarks\"><ol><li><a href=\"ch1.xhtml\">One</a></li></ol></nav>"
      "</body></html>");
  ASSERT_EQ(entries.size(), 1u);
  EXPECT_EQ(entries[0].title, "One");
}

TEST(TocNavParser, UntypedNavAndBareAnchor) {
  const auto entries = parseNav(
      "<html><body><nav><ol><a href=\"ch1.xhtml\">One</a>"
      "<li><a href=\"ch2.xhtml\"></a></li></ol></nav></body></html>");
  ASSERT_EQ(entries.size(), 2u);
  EXPECT_EQ(entries[0].title, "One");
  EXPECT_EQ(entries[1].title, "ch2");  // empty label falls back to file stem
}

int resolve(const std::string& target, const std::vector<std::string>& spine) {
  toc_href::HrefMatcher matcher(target);
  for (size_t i = 0; i < spine.size(); ++i) matcher.consider(static_cast<int>(i), spine[i]);
  return matcher.result();
}

TEST(TocHref, ExactBeatsFallbacks) {
  EXPECT_EQ(resolve("OEBPS/Text/ch1.xhtml", {"oebps/text/ch1.xhtml", "OEBPS/Text/ch1.xhtml"}), 1);
}

TEST(TocHref, CaseInsensitiveUniqueOnly) {
  EXPECT_EQ(resolve("OEBPS/Text/CH1.xhtml", {"cover.xhtml", "OEBPS/text/ch1.xhtml"}), 1);
  // Two spine files differing only by case: ambiguous, never guessed.
  EXPECT_EQ(resolve("OEBPS/Text/CH1.xhtml", {"OEBPS/text/ch1.xhtml", "OEBPS/Text/ch1.xhtml"}), -1);
}

TEST(TocHref, BasenameUniqueOnly) {
  EXPECT_EQ(resolve("OEBPS/ncx/ch2.xhtml", {"OEBPS/Text/ch1.xhtml", "OEBPS/Text/ch2.xhtml"}), 1);
  EXPECT_EQ(resolve("ch2.xhtml", {"a/ch2.xhtml", "b/ch2.xhtml"}), -1);
  EXPECT_EQ(resolve("OEBPS/Text/missing.xhtml", {"OEBPS/Text/ch1.xhtml"}), -1);
}

}  // namespace
