#pragma once

#include <algorithm>
#include <cstdint>

#include "Rect.h"
#include "images/SamLogo.h"

// User-selected portrait + dog + circular border + SamOS wordmark.
// Immutable Flash pixels; reuse the existing framebuffer with no heap allocation.
namespace SamBrandMark {
constexpr Rect fit(const Rect box) {
  const int height = std::max(
      0, std::min({box.height, SamLogoAsset::height, box.width * SamLogoAsset::height / SamLogoAsset::width}));
  const int width = height * SamLogoAsset::width / SamLogoAsset::height;
  return Rect{box.x + (box.width - width) / 2, box.y + (box.height - height) / 2, width, height};
}

constexpr bool pixel(const int x, const int y, const uint8_t phase) {
  if (x < 0 || y < 0 || x >= SamLogoAsset::width || y >= SamLogoAsset::height) return false;
  const int index = y * (SamLogoAsset::width / 8) + x / 8;
  const uint8_t mask = 0x80U >> (x % 8);
  if (phase == 0) return (SamLogoAsset::circleBits[index] & mask) == 0;
  if ((SamLogoAsset::bits[index] & mask) != 0) return false;
  if (phase >= 3 || (SamLogoAsset::circleBits[index] & mask) == 0) return true;
  return y < SamLogoAsset::wordmarkTop && (phase >= 2 || x < SamLogoAsset::personRight);
}

// The portrait badge (person, dog and its own circular ring) occupies this
// square of the asset: the ring fits a circle centred near (192, 188) with an
// outer radius of 188 px. scripts/tests/test_samos_logo_asset.py re-derives it.
constexpr int badgeX = 4, badgeY = 0, badgeSize = 376;

// Area-sampled badge: each target pixel inks when at least `threshold`/16 of its
// source block is ink, so the thin ring stays an even line when shrunk.
template <typename Renderer>
void drawBadge(const Renderer& renderer, const Rect box, const int threshold = 7) {
  const int size = std::min(box.width, box.height);
  if (size <= 0) return;
  for (int y = 0; y < size; ++y) {
    const int y0 = badgeY + y * badgeSize / size;
    const int y1 = std::max(y0 + 1, badgeY + (y + 1) * badgeSize / size);
    for (int x = 0; x < size; ++x) {
      const int x0 = badgeX + x * badgeSize / size;
      const int x1 = std::max(x0 + 1, badgeX + (x + 1) * badgeSize / size);
      int ink = 0;
      for (int sy = y0; sy < y1 && sy < SamLogoAsset::wordmarkTop; ++sy)
        for (int sx = x0; sx < x1; ++sx) ink += pixel(sx, sy, 3) ? 1 : 0;
      if (ink * 16 >= threshold * (y1 - y0) * (x1 - x0)) renderer.drawPixel(box.x + x, box.y + y, true);
    }
  }
}

template <typename Renderer>
void draw(const Renderer& renderer, const Rect box, const uint8_t phase) {
  const Rect mark = fit(box);
  if (mark.width <= 0 || mark.height <= 0) return;
  for (int y = 0; y < mark.height; ++y) {
    const int sourceY = y * SamLogoAsset::height / mark.height;
    for (int x = 0; x < mark.width; ++x) {
      if (pixel(x * SamLogoAsset::width / mark.width, sourceY, phase)) {
        renderer.drawPixel(mark.x + x, mark.y + y, true);
      }
    }
  }
}
}  // namespace SamBrandMark
