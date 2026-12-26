#pragma once
// Host-test stub: only the GfxRenderer surface SamBarcode.cpp touches.
// Signatures mirror lib/GfxRenderer/GfxRenderer.h; nothing is drawn.
class GfxRenderer {
 public:
  struct ClipScope {
    ClipScope(const GfxRenderer&, int, int, int, int) {}
    ClipScope(const ClipScope&) = delete;
    ClipScope& operator=(const ClipScope&) = delete;
  };

  void fillRect(int, int, int, int, bool = true) const {}
  int getTextWidth(int, const char*) const { return 0; }
  void drawText(int, int, int, const char*, bool = true) const {}
  int getLineHeight(int) const { return 0; }
};
