#pragma once
#ifdef SAMOS_PRODUCT

#include <GfxRenderer.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "Rect.h"
#include "images/SamDefaultImages.h"

// Draws the built-in SamOS standby/shutdown pictures (RLE in flash, decoded
// streaming with no heap allocation). The 480x800 source is fit into the
// target rect preserving aspect; at the native panel size it is 1:1. White
// pixels are not painted: the caller clears the frame first.
namespace SamDefaultImage {

inline void drawRle(const GfxRenderer& renderer, const uint8_t* rle, const size_t rleBytes, const Rect& box) {
  if (!rle || box.width <= 0 || box.height <= 0) return;
  const int srcW = SamDefaultImages::kWidth;
  const int srcH = SamDefaultImages::kHeight;
  const int drawnH = std::min(box.height, box.width * srcH / srcW);
  const int drawnW = std::min(box.width, drawnH * srcW / srcH);
  if (drawnW <= 0 || drawnH <= 0) return;
  const int originX = box.x + (box.width - drawnW) / 2;
  const int originY = box.y + (box.height - drawnH) / 2;
  const int rowBytes = srcW / 8;

  size_t pos = 0;
  int byteIndex = 0;   // index into the packed stream
  int paintedRow = -1; // last source row painted (downscale keeps one row per target row)
  while (pos + 1 < rleBytes) {
    const int run = rle[pos];
    const uint8_t byte = rle[pos + 1];
    pos += 2;
    for (int i = 0; i < run; ++i, ++byteIndex) {
      if (byte == 0) continue;
      const int srcY = byteIndex / rowBytes;
      if (srcY >= srcH) return;
      const int targetY = originY + srcY * drawnH / srcH;
      if (drawnH < srcH && paintedRow >= 0 && srcY != paintedRow &&
          originY + paintedRow * drawnH / srcH == targetY) {
        continue;  // a previous source row already owns this target row
      }
      paintedRow = srcY;
      const int srcX0 = (byteIndex % rowBytes) * 8;
      for (int bit = 0; bit < 8; ++bit) {
        if ((byte & (0x80 >> bit)) == 0) continue;
        renderer.drawPixel(originX + (srcX0 + bit) * drawnW / srcW, targetY, true);
      }
    }
  }
}

inline void drawStandby(const GfxRenderer& renderer, const Rect& box) {
  drawRle(renderer, SamDefaultImages::kSamStandbyRle, sizeof(SamDefaultImages::kSamStandbyRle), box);
}

inline void drawShutdown(const GfxRenderer& renderer, const Rect& box) {
  drawRle(renderer, SamDefaultImages::kSamShutdownRle, sizeof(SamDefaultImages::kSamShutdownRle), box);
}

}  // namespace SamDefaultImage
#endif
