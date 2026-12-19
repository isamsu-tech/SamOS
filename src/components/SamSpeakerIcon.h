#pragma once
#ifdef SAMOS_PRODUCT
#include <GfxRenderer.h>

#include <algorithm>
#include <cmath>
#include <initializer_list>

#include "Rect.h"

// SamOS pronunciation speaker: a solid speaker silhouette (body + filled
// cone) with three sound arcs on its right, like the common volume glyph.
// One shared drawing for the home vocab card and the dictionary
// pronunciation buttons so the two can never drift apart. Drawn per pixel
// from a 48x48 design grid scaled into `box`, so it stays crisp 1-bit ink
// at any size and needs no bitmap asset or heap.
inline void samDrawSpeakerIcon(const GfxRenderer& renderer, const Rect& box, const bool black = true) {
  const int size = std::min(box.width, box.height);
  if (size <= 0) return;
  const int x0 = box.x + (box.width - size) / 2;
  const int y0 = box.y + (box.height - size) / 2;
  // Design grid: speaker body u 6..15, cone flaring to u 27 with
  // half-height 5 -> 15 around v 24; arcs centred on the cone mouth
  // (27, 24) at radii 7/12/17, spanning about +/-50 degrees.
  for (int y = 0; y < size; ++y) {
    const float v = (y + 0.5f) * 48.0f / size;
    const float dv = std::fabs(v - 24.0f);
    for (int x = 0; x < size; ++x) {
      const float u = (x + 0.5f) * 48.0f / size;
      bool ink = false;
      if (u >= 6.0f && u < 27.0f) {
        // Solid body and cone: half-height grows linearly past the body.
        const float half = u < 15.0f ? 5.0f : 5.0f + (u - 15.0f) * (10.0f / 12.0f);
        ink = dv <= half;
      } else if (u >= 27.0f) {
        const float du = u - 27.0f;
        // Angular gate without atan2: |dv| <= du * tan(50 deg).
        if (dv <= du * 1.19f) {
          const float dist = std::sqrt(du * du + dv * dv);
          for (const float radius : {7.0f, 12.0f, 17.0f}) {
            if (std::fabs(dist - radius) <= 1.7f) ink = true;
          }
        }
      }
      if (ink) renderer.drawPixel(x0 + x, y0 + y, black);
    }
  }
}
#endif  // SAMOS_PRODUCT
