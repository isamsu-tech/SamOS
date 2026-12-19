#include "TocNavParser.h"

#include <FsHelpers.h>
#include <Logging.h>
#include <XmlParserUtils.h>

#include <cstring>
#include <string>
#include <utility>

#include "Epub/BookMetadataCache.h"

bool TocNavParser::setup() {
  parser = XML_ParserCreate(nullptr);
  if (!parser) {
    LOG_DBG("NAV", "Couldn't allocate memory for parser");
    return false;
  }

  XML_SetUserData(parser, this);
  XML_SetElementHandler(parser, startElement, endElement);
  XML_SetCharacterDataHandler(parser, characterData);
  return true;
}

TocNavParser::~TocNavParser() { destroyXmlParser(parser); }

size_t TocNavParser::write(const uint8_t data) { return write(&data, 1); }

size_t TocNavParser::write(const uint8_t* buffer, const size_t size) {
  if (!parser) return 0;

  const uint8_t* currentBufferPos = buffer;
  auto remainingInBuffer = size;

  while (remainingInBuffer > 0) {
    void* const buf = XML_GetBuffer(parser, 1024);
    if (!buf) {
      LOG_DBG("NAV", "Couldn't allocate memory for buffer");
      destroyXmlParser(parser);
      return 0;
    }

    const auto toRead = remainingInBuffer < 1024 ? remainingInBuffer : 1024;
    memcpy(buf, currentBufferPos, toRead);

    if (XML_ParseBuffer(parser, static_cast<int>(toRead), remainingSize == toRead) == XML_STATUS_ERROR) {
      LOG_DBG("NAV", "Parse error at line %lu: %s", XML_GetCurrentLineNumber(parser),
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
// Element/attribute name without any namespace prefix, ASCII-lowercased.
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

// epub:type is a token list ("toc", "toc landmarks", ...); the old exact
// strcmp dropped the whole TOC when a generator added a second token.
bool hasToken(const char* value, const char* token) {
  const size_t tokenLen = strlen(token);
  const char* p = value;
  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
    const char* start = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') ++p;
    if (static_cast<size_t>(p - start) == tokenLen && strncmp(start, token, tokenLen) == 0) return true;
  }
  return false;
}

std::string titleFromHref(const std::string& href) {
  const size_t hash = href.find('#');
  const std::string path = hash == std::string::npos ? href : href.substr(0, hash);
  const size_t slash = path.find_last_of('/');
  std::string file = slash == std::string::npos ? path : path.substr(slash + 1);
  const size_t dot = file.find_last_of('.');
  if (dot != std::string::npos && dot > 0) file.resize(dot);
  return file;
}
}  // namespace

void TocNavParser::emitEntry(const std::string& title, const std::string& href, const int level) {
  if (!cache) return;
  std::string resolvedHref;
  std::string anchor;
  if (!href.empty()) {
    const std::string rawTarget = baseContentPath + href;
    const size_t pos = rawTarget.find('#');
    const std::string rawPath = pos == std::string::npos ? rawTarget : rawTarget.substr(0, pos);
    resolvedHref = FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(rawPath));
    if (pos != std::string::npos) {
      anchor = FsHelpers::decodeUriEscapes(rawTarget.substr(pos + 1));
    }
  }
  cache->createTocEntry(title, resolvedHref, anchor, static_cast<uint8_t>(level < 1 ? 1 : level));
}

void TocNavParser::maybeEmit(Frame& frame, const bool final) {
  if (frame.emitted) return;
  if (!frame.href.empty()) {
    if (isBlank(frame.label) && !final) return;  // anchor text may still come
    frame.emitted = true;
    emitEntry(isBlank(frame.label) ? titleFromHref(frame.href) : frame.label, frame.href, frame.level);
    return;
  }
  // Non-link heading (<li><span>Part I</span><ol>...): keep it as a
  // display-only entry so the structure (and any chapter named only there)
  // is not silently dropped. Emitted when its nested list starts, or at
  // </li> -- never before a link in the same item has had its chance.
  if (final && !isBlank(frame.heading)) {
    frame.emitted = true;
    emitEntry(frame.heading, "", frame.level);
  }
}

void XMLCALL TocNavParser::startElement(void* userData, const XML_Char* name, const XML_Char** atts) {
  auto* self = static_cast<TocNavParser*>(userData);
  const std::string tag = localName(name);

  if (self->skipNavDepth > 0) {
    self->skipNavDepth++;
    return;
  }

  if (tag == "nav" && self->navDepth == 0) {
    bool isToc = false;
    bool typed = false;
    for (int i = 0; atts[i]; i += 2) {
      const std::string attr = localName(atts[i]);
      // epub:type arrives as "epub:type" (local "type") or plain "type";
      // role="doc-toc" is the ARIA spelling of the same thing.
      if (attr == "type" || attr == "role") {
        typed = true;
        if (hasToken(atts[i + 1], "toc") || hasToken(atts[i + 1], "doc-toc")) isToc = true;
      }
    }
    if (isToc || !typed) {
      // An untyped nav is accepted: some generators omit epub:type on the
      // only nav in the book, and rejecting it dropped the whole TOC
      // (the NCX fallback in Epub::load covers a wrong guess here only
      // when this yields no usable entries).
      self->navDepth = 1;
      LOG_DBG("NAV", "Found nav toc element (typed=%d)", typed);
    } else {
      self->skipNavDepth = 1;
    }
    return;
  }
  if (self->navDepth == 0) return;
  self->navDepth++;

  if (tag == "ol" || tag == "ul") {
    // A heading-only parent item is emitted before its children.
    if (!self->stack.empty()) self->maybeEmit(self->stack.back(), true);
    self->listDepth++;
    return;
  }
  if (tag == "li") {
    Frame frame;
    frame.level = self->listDepth < 1 ? 1 : self->listDepth;
    self->stack.push_back(std::move(frame));
    return;
  }
  if (tag == "a" && self->stack.empty()) {
    // Bare anchor directly under the list (invalid, seen in the wild).
    Frame frame;
    frame.level = self->listDepth < 1 ? 1 : self->listDepth;
    frame.implicit = true;
    self->stack.push_back(std::move(frame));
  }
  if (self->stack.empty()) return;
  Frame& frame = self->stack.back();
  if (tag == "a") {
    frame.inAnchor = true;
    for (int i = 0; atts[i]; i += 2) {
      if (localName(atts[i]) == "href") {
        frame.href = atts[i + 1];
        break;
      }
    }
    return;
  }
  if (tag == "span" && !frame.inAnchor) {
    frame.inHeading = true;
  }
}

void XMLCALL TocNavParser::characterData(void* userData, const XML_Char* s, const int len) {
  auto* self = static_cast<TocNavParser*>(userData);
  if (self->navDepth == 0 || self->stack.empty()) return;
  Frame& frame = self->stack.back();
  // Anchor text including nested <span>/<b> content: character data keeps
  // arriving while inAnchor, whatever inline element wraps it.
  if (frame.inAnchor) {
    frame.label.append(s, len);
  } else if (frame.inHeading) {
    frame.heading.append(s, len);
  }
}

void XMLCALL TocNavParser::endElement(void* userData, const XML_Char* name) {
  auto* self = static_cast<TocNavParser*>(userData);
  const std::string tag = localName(name);

  if (self->skipNavDepth > 0) {
    self->skipNavDepth--;
    return;
  }
  if (self->navDepth == 0) return;

  if (tag == "a" && !self->stack.empty()) {
    Frame& frame = self->stack.back();
    frame.inAnchor = false;
    self->maybeEmit(frame, true);
    if (frame.implicit) self->stack.pop_back();
  } else if (tag == "span" && !self->stack.empty()) {
    self->stack.back().inHeading = false;
  } else if (tag == "li" && !self->stack.empty()) {
    self->maybeEmit(self->stack.back(), true);
    self->stack.pop_back();
  } else if (tag == "ol" || tag == "ul") {
    if (self->listDepth > 0) self->listDepth--;
  }

  self->navDepth--;
  if (self->navDepth == 0) {
    self->listDepth = 0;
    self->stack.clear();
    LOG_DBG("NAV", "Finished parsing nav toc");
  }
}
