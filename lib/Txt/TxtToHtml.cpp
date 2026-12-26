#include "TxtToHtml.h"

#include <FsHelpers.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>

#ifdef SAMOS_LEGACY_PRODUCT
#include "MarkdownFormatter.h"
#endif

const char* TxtToHtml::cacheVersionTag(std::string_view filename) {
#ifdef SAMOS_LEGACY_PRODUCT
  if (FsHelpers::hasMarkdownExtension(filename))
#ifdef SAMOS_PRODUCT
    return "<!-- MD_CACHE_VERSION: 6 -->";
#else
    return "<!-- MD_CACHE_VERSION: 5 -->";
#endif
#endif
#ifdef SAMOS_PRODUCT
  // v5 (SamOS v3.6): TXT is split into one spine per chapter; a cached
  // whole-book html/0.html must not validate against the chapter layout.
  return FsHelpers::hasMarkdownExtension(filename) ? "<!-- MD_CACHE_VERSION: 2 -->" : "<!-- TXT_CACHE_VERSION: 5 -->";
#else
  return FsHelpers::hasMarkdownExtension(filename) ? "<!-- MD_CACHE_VERSION: 2 -->" : "<!-- TXT_CACHE_VERSION: 2 -->";
#endif
}

bool TxtToHtml::stream(std::string_view filename, void* readerCtx, int (*readFn)(void*, uint8_t*, size_t), Print& out) {
  return stream(filename, readerCtx, readFn, out, Options{});
}

bool TxtToHtml::stream(std::string_view filename, void* readerCtx, int (*readFn)(void*, uint8_t*, size_t), Print& out,
                       const Options& options) {
  constexpr size_t BUFFER_SIZE = 8192;
  // Two fixed 8 KiB buffers, allocated once per conversion; task stacks cannot hold them.
  auto inBuf = makeUniqueNoThrow<uint8_t[]>(BUFFER_SIZE);
  auto outBuf = makeUniqueNoThrow<uint8_t[]>(BUFFER_SIZE);
  if (!inBuf || !outBuf) {
    LOG_ERR("TXT", "OOM: TXT/MD HTML streaming buffers (%zu bytes)", BUFFER_SIZE * 2);
    return false;
  }
#ifdef SAMOS_LEGACY_PRODUCT
  const bool markdown = FsHelpers::hasMarkdownExtension(filename);
  // MD splits the existing 8 KiB input allocation: 1 KiB read, 4 KiB line,
  // 3 KiB lookahead header. No new heap; overlong lines remain literal.
  const size_t readCapacity = markdown ? 1024 : BUFFER_SIZE;
#else
  constexpr size_t readCapacity = BUFFER_SIZE;
#endif

  size_t outPos = 0;
  bool outputOk = true;
  const auto flushOut = [&] {
    if (outPos) {
      outputOk = outputOk && out.write(outBuf.get(), outPos) == outPos;
      outPos = 0;
    }
  };
  const auto writeByte = [&](const uint8_t b) {
    outBuf[outPos++] = b;
    if (outPos == BUFFER_SIZE) flushOut();
  };
  const auto writeStr = [&](const std::string_view s) {
    for (const char c : s) writeByte(static_cast<uint8_t>(c));
  };
  const auto escaped = [&](const uint8_t b) {
    switch (b) {
      case '&':
        writeStr("&amp;");
        break;
      case '<':
        writeStr("&lt;");
        break;
      case '>':
        writeStr("&gt;");
        break;
      default:
        writeByte(b);
        break;
    }
  };

  writeStr("<?xml version=\"1.0\" encoding=\"utf-8\"?>\n");
  writeStr(cacheVersionTag(filename));
  writeStr("\n<!DOCTYPE html>\n<html>\n<head><title>");
  const std::string title = FsHelpers::getFileNameWithoutExtension(filename);
  for (const char c : title) escaped(static_cast<uint8_t>(c));
  writeStr("</title></head>\n<body>\n");

  size_t inputPos = 0;
  int inputSize = 0;
  uint8_t stash[4] = {};
  size_t stashPos = sizeof(stash);  // bytes in [stashPos, 4) replay next
  uint32_t source = options.sourceStart;
  uint32_t visible = 1;  // The body opens with one newline, counted by ChapterHtmlSlimParser.
  bool readError = false;
  const auto readByte = [&]() -> int {
    if (stashPos < sizeof(stash)) {
      ++source;
      return stash[stashPos++];
    }
    if (inputPos == static_cast<size_t>(inputSize)) {
      inputSize = readFn(readerCtx, inBuf.get(), readCapacity);
      inputPos = 0;
      if (inputSize <= 0) {
        readError = inputSize < 0;
        inputSize = 0;
        return -1;
      }
      if (inputSize > static_cast<int>(readCapacity)) {
        readError = true;
        return -1;
      }
    }
    if (source == UINT32_MAX) {
      readError = true;
      return -1;
    }
    ++source;
    return inBuf[inputPos++];
  };
  const auto map = [&](const uint32_t pos, const uint8_t width, const uint8_t step) {
    if (options.map && !options.map(options.context, pos, visible, width, step)) outputOk = false;
  };
#ifdef SAMOS_LEGACY_PRODUCT
  struct MarkdownContext {
    const Options& options;
    uint32_t& visible;
    bool& ok;
    const decltype(writeStr)& write;
    const decltype(escaped)& escape;
  } markdownContext{options, visible, outputOk, writeStr, escaped};
  MarkdownFormatter formatter(
      {&markdownContext,
       [](void* opaque, std::string_view text) { static_cast<MarkdownContext*>(opaque)->write(text); },
       [](void* opaque, uint32_t source, const uint8_t* character, uint8_t width, uint8_t utf8Length, bool show,
          bool spaces) {
         auto& ctx = *static_cast<MarkdownContext*>(opaque);
         if (ctx.options.map && !ctx.options.map(ctx.options.context, source, ctx.visible, width, show ? 1 : 0))
           ctx.ok = false;
         if (!show) return;
         ++ctx.visible;
         if (spaces && character[0] == ' ')
           ctx.write("&#160;");
         else if (character[0] < 0x20 && character[0] != '\t')
           ctx.write(" ");
         else
           for (uint8_t i = 0; i < utf8Length; ++i) ctx.escape(character[i]);
       }},
      inBuf.get() + 1024, 4096, inBuf.get() + 5120, 3072, options.encoding);
#endif

  bool atLineStart = true;
  uint32_t pendingSpaces = 0;
  uint32_t pendingStart = 0;
  const auto finishSpaces = [&](const bool keep) {
    if (!pendingSpaces) return;
    map(pendingStart, 1, keep ? 1 : 0);
    if (keep) {
      for (uint32_t i = 1; i < pendingSpaces; ++i) writeStr("&#160;");
      writeByte(' ');
      visible += pendingSpaces;
    }
    pendingSpaces = 0;
  };

  while (outputOk) {
    const uint32_t begin = source;
    const int first = readByte();
    if (first < 0) break;
    uint8_t character[8] = {static_cast<uint8_t>(first)};
    uint8_t width = 1;
    size_t utf8Length = 1;
    uint32_t codepoint = static_cast<uint8_t>(first);
    if (options.encoding == txt_encoding::Encoding::Utf8 ||
        options.encoding == txt_encoding::Encoding::Unknown) {
      if (first >= 0x80) {
        width = first >= 0xF0 ? 4 : first >= 0xE0 ? 3 : first >= 0xC2 ? 2 : 0;
        if (width == 0 || first > 0xF4) {
          readError = true;
          break;
        }
        for (uint8_t i = 1; i < width; ++i) {
          const int next = readByte();
          if (next < 0 || (next & 0xC0) != 0x80) {
            readError = true;
            break;
          }
          character[i] = static_cast<uint8_t>(next);
        }
        if (readError) break;
        if (txt_encoding::detect(character, width, true) != txt_encoding::Encoding::Utf8) {
          readError = true;
          break;
        }
        utf8Length = width;
        codepoint = 0x100;  // non-ASCII marker for the control checks below
      }
    } else {
      // Big5/GBK/GB18030/UTF-16: gather up to 4 source bytes, decode one
      // character, and push back nothing - decodeOne reports how many of
      // the gathered bytes it consumed; unconsumed bytes belong to the
      // next character, so they are replayed through a small stash.
      uint8_t raw[4] = {static_cast<uint8_t>(first), 0, 0, 0};
      size_t rawLength = 1;
      txt_encoding::DecodeResult decoded = txt_encoding::decodeOne(options.encoding, raw, rawLength, false);
      while (decoded.needsMore && rawLength < sizeof(raw)) {
        const int next = readByte();
        if (next < 0) break;
        raw[rawLength++] = static_cast<uint8_t>(next);
        decoded = txt_encoding::decodeOne(options.encoding, raw, rawLength, false);
      }
      if (decoded.needsMore) {
        // Truncated final character: emit a replacement character.
        decoded = {0xFFFD, rawLength, false, false};
      }
      width = static_cast<uint8_t>(decoded.consumed);
      codepoint = decoded.codepoint;
      utf8Length = txt_encoding::encodeUtf8(codepoint, character);
      // Replay bytes decodeOne did not consume (invalid-sequence resync).
      for (size_t i = rawLength; i-- > decoded.consumed;) {
        stash[--stashPos] = raw[i];
        --source;
      }
    }

    if (options.chapterOffset && options.chapterOffset(options.context) == begin) {
#ifdef SAMOS_LEGACY_PRODUCT
      if (markdown) formatter.beforeChapterAnchor();
#endif
      finishSpaces(true);
      char anchor[48];
      snprintf(anchor, sizeof(anchor), "<div id=\"txt-%u\"></div>", static_cast<unsigned>(begin));
      writeStr(anchor);
      if (!options.nextChapter(options.context)) {
        outputOk = false;
        break;
      }
    }
    if (begin == 0 && ((utf8Length == 3 && character[0] == 0xEF && character[1] == 0xBB && character[2] == 0xBF) ||
                       codepoint == 0xFEFF)) {
      map(begin, width, 0);
      continue;
    }
#ifdef SAMOS_LEGACY_PRODUCT
    if (markdown) {
      formatter.add(begin, character, width, static_cast<uint8_t>(utf8Length));
      continue;
    }
#endif
    if (codepoint == '\r') {
      finishSpaces(false);
      map(begin, 1, 0);
      continue;
    }
    if (codepoint == '\n') {
      finishSpaces(false);
      map(begin, 1, 0);
      writeStr("<br />");
      atLineStart = true;
      continue;
    }
    if (codepoint == ' ' && !atLineStart) {
      if (!pendingSpaces) pendingStart = begin;
      ++pendingSpaces;
      continue;
    }
    finishSpaces(true);
    map(begin, width, 1);
    ++visible;
    if (codepoint == ' ')
      writeStr("&#160;");
    else if (codepoint < 0x20 && codepoint != '\t')
      writeByte(' ');
    else
      for (size_t i = 0; i < utf8Length; ++i) escaped(character[i]);
    if (codepoint != ' ') atLineStart = false;
  }
#ifdef SAMOS_LEGACY_PRODUCT
  if (markdown && !readError && outputOk) formatter.finish();
#endif
  finishSpaces(false);
  map(source, 0, 0);  // EOF sentinel; no footer whitespace belongs to the source file.
  if (readError || !outputOk) {
    LOG_ERR("TXT", "TXT/MD conversion failed: %.*s", static_cast<int>(filename.size()), filename.data());
    return false;
  }
  writeStr("\n</body>\n</html>\n");
  flushOut();
  return outputOk;
}

bool TxtToHtml::stream(std::string_view filename, std::string_view content, Print& out) {
  struct ViewReader {
    std::string_view text;
    size_t pos = 0;
  } reader{content};
  return stream(
      filename, &reader,
      [](void* ctx, uint8_t* buf, size_t capacity) -> int {
        auto& reader = *static_cast<ViewReader*>(ctx);
        const size_t count = std::min(capacity, reader.text.size() - reader.pos);
        memcpy(buf, reader.text.data() + reader.pos, count);
        reader.pos += count;
        return static_cast<int>(count);
      },
      out);
}
