#pragma once
#include <GfxRenderer.h>

#include <cstddef>

#include "ScreenshotInfo.h"

class ScreenshotUtil {
 public:
  // Capture the current framebuffer to /screenshots as a BMP named with the
  // date/time and a sequence number (never overwriting an existing file).
  // messageFeedback shows a saved/failed popup + vibration after the file
  // is written (the popup itself is not in the image); otherwise the
  // historical border flash is used. Returns whether the file was saved.
  static bool takeScreenshot(GfxRenderer& renderer, bool messageFeedback = false);
  static bool saveFramebufferAsBmp(const char* filename, const uint8_t* framebuffer, int width, int height);

  // Deferred capture for the control center: the panel arms this and closes;
  // ActivityManager consumes it after the pop, once the screen underneath
  // has repainted, so the image is the restored page, not the panel.
  static void requestDeferredScreenshot();
  static bool deferredScreenshotPending();
  static bool consumeDeferredScreenshot();

 private:
  static void buildFilename(const ScreenshotInfo& info, char* buf, size_t bufSize);
};
