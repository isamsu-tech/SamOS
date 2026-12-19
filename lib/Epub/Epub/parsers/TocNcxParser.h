#pragma once
#include <Print.h>
#include <expat.h>

#include <string>
#include <vector>

class BookMetadataCache;

class TocNcxParser final : public Print {
  const std::string& baseContentPath;
  size_t remainingSize;
  XML_Parser parser = nullptr;
  BookMetadataCache* cache;

  // One frame per open <navPoint>. A single shared label/src pair (the old
  // design) lost entries whenever a nested navPoint opened before the
  // parent's label/content, or <content> came before <navLabel>: the
  // nested point cleared the parent's data, and emitting on </content>
  // dropped a point whose label had not been seen yet. Frames keep each
  // point's data separate; an entry is emitted as soon as both label and
  // src are known (preserving document order for well-formed NCX), or at
  // </navPoint> as a last resort.
  struct Frame {
    std::string label;
    std::string src;
    bool inLabel = false;
    bool emitted = false;
  };
  std::vector<Frame> stack;
  bool inNavMap = false;

  void maybeEmit(Frame& frame, bool final);
  static void startElement(void* userData, const XML_Char* name, const XML_Char** atts);
  static void characterData(void* userData, const XML_Char* s, int len);
  static void endElement(void* userData, const XML_Char* name);

 public:
  explicit TocNcxParser(const std::string& baseContentPath, const size_t xmlSize, BookMetadataCache* cache)
      : baseContentPath(baseContentPath), remainingSize(xmlSize), cache(cache) {}
  ~TocNcxParser() override;

  bool setup();

  size_t write(uint8_t) override;
  size_t write(const uint8_t* buffer, size_t size) override;
};
