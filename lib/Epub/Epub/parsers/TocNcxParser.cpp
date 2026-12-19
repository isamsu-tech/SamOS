#include "TocNcxParser.h"

#include <FsHelpers.h>
#include <Logging.h>
#include <XmlParserUtils.h>

#include <cstring>
#include <string>

#include "Epub/BookMetadataCache.h"

bool TocNcxParser::setup() {
  parser = XML_ParserCreate(nullptr);
  if (!parser) {
    LOG_DBG("TOC", "Couldn't allocate memory for parser");
    return false;
  }

  XML_SetUserData(parser, this);
  XML_SetElementHandler(parser, startElement, endElement);
  XML_SetCharacterDataHandler(parser, characterData);
  return true;
}

TocNcxParser::~TocNcxParser() { destroyXmlParser(parser); }

size_t TocNcxParser::write(const uint8_t data) { return write(&data, 1); }

size_t TocNcxParser::write(const uint8_t* buffer, const size_t size) {
  if (!parser) return 0;

  const uint8_t* currentBufferPos = buffer;
  auto remainingInBuffer = size;

  while (remainingInBuffer > 0) {
    void* const buf = XML_GetBuffer(parser, 1024);
    if (!buf) {
      LOG_DBG("TOC", "Couldn't allocate memory for buffer");
      destroyXmlParser(parser);
      return 0;
    }

    const auto toRead = remainingInBuffer < 1024 ? remainingInBuffer : 1024;
    memcpy(buf, currentBufferPos, toRead);

    if (XML_ParseBuffer(parser, static_cast<int>(toRead), remainingSize == toRead) == XML_STATUS_ERROR) {
      LOG_DBG("TOC", "Parse error at line %lu: %s", XML_GetCurrentLineNumber(parser),
              XML_ErrorString(XML_GetErrorCode(parser)));
      destroyXmlParser(parser);
      return 0;
    }

    currentBufferPos += toRead;
    remainingInBuffer -= toRead;
    remainingSize -= toRead;
  }
  return size;
}

namespace {
// Element name without any namespace prefix, ASCII-lowercased: generators
// that emit <ncx:navPoint> (expat without namespace processing reports the
// prefixed name) otherwise match nothing and the whole TOC is dropped.
std::string localName(const XML_Char* name) {
  const char* colon = strrchr(name, ':');
  const char* local = colon ? colon + 1 : name;
  std::string out(local);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

bool isBlank(const std::string& s) {
  for (const unsigned char c : s) {
    if (c > ' ') return false;
  }
  return true;
}

// Title fallback for a navPoint with a target but no usable label: the file
// stem keeps the chapter listed and jumpable instead of silently dropping it.
std::string titleFromSrc(const std::string& src) {
  const size_t hash = src.find('#');
  const std::string path = hash == std::string::npos ? src : src.substr(0, hash);
  const size_t slash = path.find_last_of('/');
  std::string file = slash == std::string::npos ? path : path.substr(slash + 1);
  const size_t dot = file.find_last_of('.');
  if (dot != std::string::npos && dot > 0) file.resize(dot);
  return file;
}
}  // namespace

void TocNcxParser::maybeEmit(Frame& frame, const bool final) {
  if (frame.emitted || frame.src.empty()) return;
  if (isBlank(frame.label) && !final) return;  // label may still be coming
  frame.emitted = true;
  if (!cache) return;

  const std::string rawTarget = baseContentPath + frame.src;
  const size_t pos = rawTarget.find('#');
  const std::string rawPath = pos == std::string::npos ? rawTarget : rawTarget.substr(0, pos);
  std::string href = FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(rawPath));
  std::string anchor;
  if (pos != std::string::npos) {
    anchor = FsHelpers::decodeUriEscapes(rawTarget.substr(pos + 1));
  }
  const std::string title = isBlank(frame.label) ? titleFromSrc(frame.src) : frame.label;
  cache->createTocEntry(title, href, anchor, static_cast<uint8_t>(stack.size()));
}

void XMLCALL TocNcxParser::startElement(void* userData, const XML_Char* name, const XML_Char** atts) {
  auto* self = static_cast<TocNcxParser*>(userData);
  const std::string tag = localName(name);

  if (tag == "navmap") {
    self->inNavMap = true;
    return;
  }
  if (!self->inNavMap) return;

  if (tag == "navpoint") {
    self->stack.emplace_back();
    return;
  }
  if (self->stack.empty()) return;
  Frame& frame = self->stack.back();

  if (tag == "navlabel") {
    frame.inLabel = true;
    return;
  }
  if (tag == "content" && !frame.inLabel) {
    for (int i = 0; atts[i]; i += 2) {
      if (localName(atts[i]) == "src") {
        frame.src = atts[i + 1];
        break;
      }
    }
  }
}

void XMLCALL TocNcxParser::characterData(void* userData, const XML_Char* s, const int len) {
  auto* self = static_cast<TocNcxParser*>(userData);
  if (self->stack.empty()) return;
  Frame& frame = self->stack.back();
  // All text inside <navLabel>, not only <text>: labels wrapped in <span>
  // or bare text were dropped by the old state machine, taking the whole
  // chapter entry with them.
  if (frame.inLabel) frame.label.append(s, len);
}

void XMLCALL TocNcxParser::endElement(void* userData, const XML_Char* name) {
  auto* self = static_cast<TocNcxParser*>(userData);
  const std::string tag = localName(name);

  if (tag == "navmap") {
    self->inNavMap = false;
    return;
  }
  if (self->stack.empty()) return;
  Frame& frame = self->stack.back();

  if (tag == "navlabel") {
    frame.inLabel = false;
    self->maybeEmit(frame, false);
    return;
  }
  if (tag == "content") {
    self->maybeEmit(frame, false);
    return;
  }
  if (tag == "navpoint") {
    self->maybeEmit(frame, true);
    self->stack.pop_back();
  }
}
