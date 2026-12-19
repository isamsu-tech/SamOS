#pragma once

#include <I18n.h>

#include <vector>

#include "activities/UiListActivity.h"

// Apps menu — the single entry-point on the home screen for all non-reader sub-apps
// (Sudoku, Gomoku, Ugly Avatar, ...). The full list is the constexpr `kAppEntries` table
// in AppsMenuActivity.cpp; add a new app by assigning a stable AppId, appending one row,
// and adding goTo<App>() in ActivityManager. See src/activities/apps/README.md.
class AppsMenuActivity final : public UiListActivity {
 public:
  AppsMenuActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : UiListActivity("AppsMenu", renderer, mappedInput) {}
  ~AppsMenuActivity() override = default;

  void onEnter() override;
#ifdef SAMOS_PRODUCT
  void render(RenderLock&&) override;
#endif
  MainTab mainTab() const override { return MainTab::Apps; }
  void selectMainTabContentEdge(MainTabContentEdge edge) override;

  static int getAppCount();
  static StrId getAppTitleId(int appIndex);
  static bool isAppVisible(int appIndex);
  static bool setAppVisible(int appIndex, bool visible);

 private:
  static int getVisibleAppCount();
  static int getAppIndexForVisibleIndex(int visibleIndex);
  int listCount() const override { return getVisibleAppCount(); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  bool handleCustomInput() override;
  void onBackButton() override;
  void drawChrome() override;
  void drawFooter() override;
  bool usesIconLayout() const;
  Rect appContentRect() const;
  int iconIndexFromPoint(int x, int y) const;
  void rebuildRowItems();
  void openSelected();
  void drawIconGrid(const Rect& rect, int visibleCount, bool showSelection) const;
#ifdef SAMOS_PRODUCT
  // SamOS ten-grid (apps-mockup.png, 3+3+3+1) with a placeholder notice band.
  char samNotice[96]{};
  unsigned long samNoticeUntil = 0;
  bool samNoticeShown = false;
  bool samFullRender = true;
  int samRenderedSelected = -1;
  bool samRenderedShowFocus = false;
  Rect samCellRect(int index) const;
  Rect samNoticeRect() const;
  void drawSamCell(int index, bool focused) const;
  void drawSamNotice() const;
  void samShowNotice(const char* text);
#endif

  // Allocated once on entry and reused for every repaint. The app catalog is
  // bounded to 32 entries; dynamic storage avoids pinning the maximum in every
  // live Apps activity while keeping render allocation-free.
  std::vector<freeink::ui::ListItem> rowItems;
};
