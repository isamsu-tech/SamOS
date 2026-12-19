#include "Page.h"

#include "VerticalText.h"

#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <Serialization.h>

namespace {

template <typename Predicate>
void renderFilteredPageElements(const std::vector<std::unique_ptr<PageElement>>& elements, GfxRenderer& renderer,
                                const int fontId, const int xOffset, const int yOffset, const bool vertical,
                                const int contentWidth, const int cellWidth, Predicate&& predicate) {
  for (const auto& element : elements) {
    if (predicate(*element)) {
      element->render(renderer, fontId, xOffset, yOffset, vertical, contentWidth, cellWidth);
    }
  }
}

// Screen position of an image's top-left. Layout x runs along the column
// (screen y) and layout y is the column-stack offset, so the image's right
// edge sits at xOffset+contentWidth-yPos.
void imageScreenPos(const PageImage& image, const int xOffset, const int yOffset, const bool vertical,
                    const int contentWidth, int& screenX, int& screenY) {
  if (vertical) {
    screenX = xOffset + contentWidth - image.yPos - image.getImageBlock().getWidth();
    screenY = yOffset + image.xPos;
  } else {
    screenX = image.xPos + xOffset;
    screenY = image.yPos + yOffset;
  }
}

}  // namespace

void Page::addFootnote(const char* number, const char* href) {
  if (footnotes.size() >= MAX_FOOTNOTES_PER_PAGE || footnotes.allocationFailed()) return;

  auto* entry = footnotes.append();
  if (!entry) {
    LOG_ERR("PGE", "OOM: footnote storage (%u bytes)",
            static_cast<unsigned>(FootnoteList::MAX_SIZE * sizeof(FootnoteEntry)));
    return;
  }
  strncpy(entry->number, number, sizeof(entry->number) - 1);
  entry->number[sizeof(entry->number) - 1] = '\0';
  strncpy(entry->href, href, sizeof(entry->href) - 1);
  entry->href[sizeof(entry->href) - 1] = '\0';
}

bool Page::addLink(const char* href, const int16_t x, const int16_t y, const int16_t width, const int16_t height) {
  if (!href || width <= 0 || height <= 0 || links.size() >= MAX_LINKS_PER_PAGE) return false;
  const size_t hrefLen = strnlen(href, sizeof(PageLink::href));
  if (hrefLen == 0 || hrefLen == sizeof(PageLink::href)) return false;

  auto* link = links.append();
  if (!link) {
    if (links.allocationFailed()) {
      LOG_ERR("PGE", "OOM: page link storage (%u bytes)",
              static_cast<unsigned>(PageLinkList::MAX_SIZE * sizeof(PageLink)));
    }
    return false;
  }
  memcpy(link->href, href, hrefLen + 1);
  link->x = x;
  link->y = y;
  link->width = width;
  link->height = height;
  return true;
}

void PageLine::render(GfxRenderer& renderer, const int fontId, const int xOffset, const int yOffset,
                      const bool vertical, const int contentWidth, const int cellWidth) {
  if (!vertical) {
    block->render(renderer, fontId, xPos + xOffset, yPos + yOffset);
    return;
  }
  const int rubyShift = block->getRubyShift(renderer.getFontAscenderSize(fontId));
  const int colLeft = vertical_text::columnLeft(xOffset, contentWidth, yPos, cellWidth + rubyShift);
  block->renderVertical(renderer, fontId, colLeft, yOffset + xPos, cellWidth);
}

bool PageLine::serialize(HalFile& file) {
  serialization::writePod(file, xPos);
  serialization::writePod(file, yPos);

  // serialize TextBlock pointed to by PageLine
  return block->serialize(file);
}

std::unique_ptr<PageLine> PageLine::deserialize(HalFile& file) {
  int16_t xPos = 0;
  int16_t yPos = 0;
  if (!serialization::readPod(file, xPos) || !serialization::readPod(file, yPos)) return nullptr;

  auto tb = TextBlock::deserialize(file);
  if (!tb) {
    LOG_ERR("PGE", "Deserialization failed: null TextBlock");
    return nullptr;
  }

  auto line = makeUniqueNoThrow<PageLine>(std::move(tb), xPos, yPos);
  if (!line) {
    LOG_ERR("PGE", "Deserialization failed: could not allocate PageLine");
    return nullptr;
  }
  return line;
}

void PageImage::render(GfxRenderer& renderer, const int fontId, const int xOffset, const int yOffset,
                       const bool vertical, const int contentWidth, const int cellWidth) {
  (void)fontId;
  (void)cellWidth;
  int screenX = 0;
  int screenY = 0;
  imageScreenPos(*this, xOffset, yOffset, vertical, contentWidth, screenX, screenY);
  imageBlock->render(renderer, screenX, screenY);
}

void PageImage::renderPlaceholder(GfxRenderer& renderer, const int xOffset, const int yOffset, const bool vertical,
                                  const int contentWidth) const {
  int screenX = 0;
  int screenY = 0;
  imageScreenPos(*this, xOffset, yOffset, vertical, contentWidth, screenX, screenY);
  imageBlock->renderPlaceholder(renderer, screenX, screenY);
}

bool PageImage::serialize(HalFile& file) {
  serialization::writePod(file, xPos);
  serialization::writePod(file, yPos);

  // serialize ImageBlock
  return imageBlock->serialize(file);
}

std::unique_ptr<PageImage> PageImage::deserialize(HalFile& file) {
  int16_t xPos = 0;
  int16_t yPos = 0;
  if (!serialization::readPod(file, xPos) || !serialization::readPod(file, yPos)) return nullptr;

  auto ib = ImageBlock::deserialize(file);
  if (!ib) {
    LOG_ERR("PGE", "Deserialization failed: null ImageBlock");
    return nullptr;
  }
  auto image = makeUniqueNoThrow<PageImage>(std::move(ib), xPos, yPos);
  if (!image) {
    LOG_ERR("PGE", "Deserialization failed: could not allocate PageImage");
    return nullptr;
  }
  return image;
}

void PageHorizontalRule::render(GfxRenderer& renderer, const int fontId, const int xOffset, const int yOffset,
                                const bool vertical, const int contentWidth, const int cellWidth) {
  (void)fontId;
  (void)cellWidth;
  if (width == 0 || thickness == 0) {
    return;
  }
  if (vertical) {
    // A rule between paragraphs becomes a vertical rule between columns.
    const int x = xOffset + contentWidth - yPos - 1;
    renderer.drawLine(x, yOffset + xPos, x, yOffset + xPos + width - 1, thickness, true);
    return;
  }
  renderer.drawLine(xPos + xOffset, yPos + yOffset, xPos + xOffset + width - 1, yPos + yOffset, thickness, true);
}

bool PageHorizontalRule::serialize(HalFile& file) {
  serialization::writePod(file, xPos);
  serialization::writePod(file, yPos);
  serialization::writePod(file, width);
  serialization::writePod(file, thickness);
  return true;
}

std::unique_ptr<PageHorizontalRule> PageHorizontalRule::deserialize(HalFile& file) {
  int16_t xPos = 0;
  int16_t yPos = 0;
  uint16_t width = 0;
  uint8_t thickness = 0;
  if (!serialization::readPod(file, xPos) || !serialization::readPod(file, yPos) ||
      !serialization::readPod(file, width) || !serialization::readPod(file, thickness)) {
    return nullptr;
  }

  if (width == 0 || thickness == 0) {
    LOG_ERR("PGE", "Deserialization failed: invalid horizontal rule metadata (width=%u thickness=%u)", width,
            thickness);
    return nullptr;
  }

  auto rule = makeUniqueNoThrow<PageHorizontalRule>(width, thickness, xPos, yPos);
  if (!rule) {
    LOG_ERR("PGE", "Deserialization failed: could not allocate PageHorizontalRule");
    return nullptr;
  }
  return rule;
}

void Page::render(GfxRenderer& renderer, const int fontId, const int xOffset, const int yOffset, const bool vertical,
                  const int contentWidth, const int cellWidth) const {
  renderFilteredPageElements(elements, renderer, fontId, xOffset, yOffset, vertical, contentWidth, cellWidth,
                             [](const PageElement&) { return true; });
}

void Page::renderImages(GfxRenderer& renderer, const int fontId, const int xOffset, const int yOffset,
                        const bool vertical, const int contentWidth) const {
  renderFilteredPageElements(elements, renderer, fontId, xOffset, yOffset, vertical, contentWidth, 0,
                             [](const PageElement& element) { return element.getTag() == TAG_PageImage; });
}

void Page::renderWithImagePlaceholders(GfxRenderer& renderer, const int fontId, const int xOffset, const int yOffset,
                                       const bool vertical, const int contentWidth, const int cellWidth) const {
  for (const auto& element : elements) {
    if (element->getTag() == TAG_PageImage) {
      static_cast<const PageImage&>(*element).renderPlaceholder(renderer, xOffset, yOffset, vertical, contentWidth);
    } else {
      element->render(renderer, fontId, xOffset, yOffset, vertical, contentWidth, cellWidth);
    }
  }
}

void Page::extractImagesNeedingDecode() {
  for (auto& element : elements) {
    if (element->getTag() != TAG_PageImage) continue;
    auto& image = static_cast<PageImage&>(*element).getImageBlock();
    if (image.needsDecode()) image.ensureExtracted();
  }
}

void Page::cacheImagesNeedingDecode(GfxRenderer& renderer, const int xOffset, const int yOffset, const bool vertical,
                                    const int contentWidth) {
  for (auto& element : elements) {
    if (element->getTag() != TAG_PageImage) continue;
    auto& image = static_cast<PageImage&>(*element);
    if (image.getImageBlock().needsDecode()) {
      int screenX = 0;
      int screenY = 0;
      imageScreenPos(image, xOffset, yOffset, vertical, contentWidth, screenX, screenY);
      image.getImageBlock().cacheDecodedImage(renderer, screenX, screenY);
    }
  }
}

bool Page::warmImages(GfxRenderer& renderer, int xOffset, int yOffset, CancelCheck cancellation, const bool vertical,
                      const int contentWidth) {
  for (auto& element : elements) {
    if (cancellation.isCancelled()) return false;
    if (element->getTag() != TAG_PageImage) continue;
    auto& image = static_cast<PageImage&>(*element);
    auto& block = image.getImageBlock();
    if (!block.needsDecode()) continue;
    if (!block.ensureExtracted(cancellation) || cancellation.isCancelled()) return false;
    int screenX = 0;
    int screenY = 0;
    imageScreenPos(image, xOffset, yOffset, vertical, contentWidth, screenX, screenY);
    if (!block.cacheDecodedImage(renderer, screenX, screenY, cancellation)) return false;
  }
  return !cancellation.isCancelled();
}

bool Page::serialize(HalFile& file) const {
  const uint16_t count = elements.size();
  serialization::writePod(file, count);

  for (const auto& el : elements) {
    // Use getTag() method to determine type
    serialization::writePod(file, static_cast<uint8_t>(el->getTag()));

    if (!el->serialize(file)) {
      return false;
    }
  }

  // Serialize footnotes (clamp to MAX_FOOTNOTES_PER_PAGE to match addFootnote/deserialize limits)
  const uint16_t fnCount = std::min<uint16_t>(footnotes.size(), MAX_FOOTNOTES_PER_PAGE);
  serialization::writePod(file, fnCount);
  for (uint16_t i = 0; i < fnCount; i++) {
    const auto& fn = footnotes[i];
    if (file.write(fn.number, sizeof(fn.number)) != sizeof(fn.number) ||
        file.write(fn.href, sizeof(fn.href)) != sizeof(fn.href)) {
      LOG_ERR("PGE", "Failed to write footnote");
      return false;
    }
  }

  const uint16_t linkCount = std::min<uint16_t>(links.size(), MAX_LINKS_PER_PAGE);
  serialization::writePod(file, linkCount);
  for (uint16_t i = 0; i < linkCount; i++) {
    const auto& link = links[i];
    if (file.write(link.href, sizeof(link.href)) != sizeof(link.href)) {
      LOG_ERR("PGE", "Failed to write link %u", i);
      return false;
    }
    serialization::writePod(file, link.x);
    serialization::writePod(file, link.y);
    serialization::writePod(file, link.width);
    serialization::writePod(file, link.height);
  }

  return true;
}

std::unique_ptr<Page> Page::deserialize(HalFile& file, const bool collectTouchLinks) {
  auto page = makeUniqueNoThrow<Page>();
  if (!page) {
    LOG_ERR("PGE", "OOM: Page (%u bytes)", static_cast<unsigned>(sizeof(Page)));
    return nullptr;
  }

  uint16_t count = 0;
  if (!serialization::readPod(file, count)) return nullptr;

  static constexpr uint16_t MAX_PAGE_ELEMENTS = 256;
  if (count > MAX_PAGE_ELEMENTS) {
    LOG_ERR("PGE", "Deserialization failed: page element count %u exceeds maximum", count);
    return nullptr;
  }
  page->elements.reserve(count);

  for (uint16_t i = 0; i < count; i++) {
    uint8_t tag = 0;
    if (!serialization::readPod(file, tag)) return nullptr;

    if (tag == TAG_PageLine) {
      auto pl = PageLine::deserialize(file);
      if (!pl) {
        return nullptr;
      }
      page->elements.push_back(std::move(pl));
    } else if (tag == TAG_PageImage) {
      auto pi = PageImage::deserialize(file);
      if (!pi) {
        return nullptr;
      }
      page->elements.push_back(std::move(pi));
    } else if (tag == TAG_PageHorizontalRule) {
      auto rule = PageHorizontalRule::deserialize(file);
      if (!rule) {
        return nullptr;
      }
      page->elements.push_back(std::move(rule));
    } else {
      LOG_ERR("PGE", "Deserialization failed: Unknown tag %u", tag);
      return nullptr;
    }
  }

  // Deserialize footnotes
  uint16_t fnCount = 0;
  if (!serialization::readPod(file, fnCount)) return nullptr;
  if (fnCount > MAX_FOOTNOTES_PER_PAGE) {
    LOG_ERR("PGE", "Invalid footnote count %u", fnCount);
    return nullptr;
  }
  if (!page->footnotes.resize(fnCount)) {
    const size_t bytesToSkip = static_cast<size_t>(fnCount) * sizeof(FootnoteEntry);
    const size_t position = file.position();
    const size_t fileSize = file.size();
    LOG_ERR("PGE", "OOM: dropping %u footnotes (%u bytes)", fnCount, static_cast<unsigned>(bytesToSkip));
    if (position > fileSize || bytesToSkip > fileSize - position || !file.seek(position + bytesToSkip)) {
      LOG_ERR("PGE", "Failed to skip footnotes after OOM");
      return nullptr;
    }
  }
  for (uint16_t i = 0; i < page->footnotes.size(); i++) {
    auto& entry = page->footnotes[i];
    if (file.read(entry.number, sizeof(entry.number)) != sizeof(entry.number) ||
        file.read(entry.href, sizeof(entry.href)) != sizeof(entry.href)) {
      LOG_ERR("PGE", "Failed to read footnote %u", i);
      return nullptr;
    }
    entry.number[sizeof(entry.number) - 1] = '\0';
    entry.href[sizeof(entry.href) - 1] = '\0';
  }

  uint16_t linkCount = 0;
  if (!serialization::readPod(file, linkCount)) return nullptr;
  if (linkCount > MAX_LINKS_PER_PAGE) {
    LOG_ERR("PGE", "Invalid link count %u", linkCount);
    return nullptr;
  }
  if (!collectTouchLinks || !page->links.resize(linkCount)) {
    constexpr size_t SERIALIZED_LINK_SIZE = FOOTNOTE_HREF_LEN + 4 * sizeof(int16_t);
    const size_t bytesToSkip = static_cast<size_t>(linkCount) * SERIALIZED_LINK_SIZE;
    const size_t position = file.position();
    const size_t fileSize = file.size();
    if (collectTouchLinks) {
      LOG_ERR("PGE", "OOM: dropping %u page links (%u bytes)", linkCount, static_cast<unsigned>(bytesToSkip));
    }
    if (position > fileSize || bytesToSkip > fileSize - position || !file.seek(position + bytesToSkip)) {
      LOG_ERR("PGE", "Failed to skip page links");
      return nullptr;
    }
    return page;
  }
  for (uint16_t i = 0; i < linkCount; i++) {
    auto& link = page->links[i];
    if (file.read(link.href, sizeof(link.href)) != sizeof(link.href)) {
      LOG_ERR("PGE", "Failed to read link %u", i);
      return nullptr;
    }
    link.href[sizeof(link.href) - 1] = '\0';
    if (!serialization::readPod(file, link.x) || !serialization::readPod(file, link.y) ||
        !serialization::readPod(file, link.width) || !serialization::readPod(file, link.height)) {
      return nullptr;
    }
    if (link.href[0] == '\0' || link.width <= 0 || link.height <= 0) {
      LOG_ERR("PGE", "Invalid link geometry %u", i);
      return nullptr;
    }
  }

  return page;
}
