#pragma once
#include <Print.h>
#include <expat.h>

#include <string>
#include <vector>

class BookMetadataCache;

// Parser for EPUB 3 nav.xhtml navigation documents.
// Extracts the table of contents from the <nav epub:type="toc"> element
// (a nav with no type/role is accepted as a fallback; landmarks/page-list
// navs are skipped).
class TocNavParser final : public Print {
  const std::string& baseContentPath;
  size_t remainingSize;
  XML_Parser parser = nullptr;
  BookMetadataCache* cache;

  // Nesting inside the toc nav: <ol>/<ul> depth gives the entry level, and
  // each open <li> keeps its own label/href frame so a nested list cannot
  // clear a parent entry that is completed after it.
  int navDepth = 0;     // >0 while inside the toc <nav> (element depth below it)
  int skipNavDepth = 0; // >0 while inside a non-toc <nav> being skipped
  int listDepth = 0;    // open <ol>/<ul> inside the toc nav

  struct Frame {
    std::string label;     // anchor text
    std::string href;
    std::string heading;   // non-link heading text (e.g. <span>Part I</span>)
    int level = 1;
    bool inAnchor = false;
    bool inHeading = false;
    bool emitted = false;
    bool implicit = false;  // bare <a> with no enclosing <li>
  };
  std::vector<Frame> stack;

  void emitEntry(const std::string& title, const std::string& href, int level);
  void maybeEmit(Frame& frame, bool final);
  static void startElement(void* userData, const XML_Char* name, const XML_Char** atts);
  static void characterData(void* userData, const XML_Char* s, int len);
  static void endElement(void* userData, const XML_Char* name);

 public:
  explicit TocNavParser(const std::string& baseContentPath, const size_t xmlSize, BookMetadataCache* cache)
      : baseContentPath(baseContentPath), remainingSize(xmlSize), cache(cache) {}
  ~TocNavParser() override;

  bool setup();

  size_t write(uint8_t) override;
  size_t write(const uint8_t* buffer, size_t size) override;
};
