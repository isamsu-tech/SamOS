#pragma once
#ifdef SAMOS_PRODUCT
#include <string>

#include "activities/UiListActivity.h"

// Settings -> Network & Sync -> WebDAV progress sync: server base URL,
// username, password (existing Zhuyin/English keyboard), manual sync, and
// the last successful sync time. Progress lives at <server>/samos/
// progress.json; see sam/SamProgressSync.h.
class SamWebDavSettingsActivity final : public UiListActivity {
 public:
  SamWebDavSettingsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);

  static constexpr int MENU_ITEMS = 5;

 private:
  void onEnter() override;
  int listCount() const override { return MENU_ITEMS; }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  const char* headerTitle() const override;

  std::string rowValues_[MENU_ITEMS];
  freeink::ui::ListItem rowItems_[MENU_ITEMS]{};
};
#endif  // SAMOS_PRODUCT
