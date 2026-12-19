#pragma once
#ifdef RICKYOS_PRODUCT
#include "activities/UiListActivity.h"
#include "components/RickyProfile.h"

#ifdef SAMOS_PRODUCT
// SamOS has no built-in avatars (v1.7): entering this page goes straight
// to the SD-card image picker. The single list row below is only the
// fallback/retry screen (import failed, or a legacy built-in index needs
// the "choose from SD" prompt); restoring the default avatar lives on
// the profile page.
#else
// Brand badge, the built-in portraits, then "import from the SD card".
#endif
class RickyAvatarPickerActivity final : public UiListActivity {
 public:
  RickyAvatarPickerActivity(GfxRenderer& renderer, MappedInputManager& input)
      : UiListActivity("RickyAvatarPicker", renderer, input) {}
#ifdef SAMOS_PRODUCT
  void onEnter() override;
#endif

 protected:
#ifdef SAMOS_PRODUCT
  int listCount() const override { return 1; }
#else
  int listCount() const override { return 1 + RickyProfile::kPresetAvatarCount + 1; }
#endif
  const char* headerTitle() const override;
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  bool handleCustomInput() override;

 private:
#ifdef SAMOS_PRODUCT
  static constexpr int IMPORT = 0;
#else
  static constexpr int IMPORT = 1 + RickyProfile::kPresetAvatarCount;
#endif
  void launchImport();
  bool failed = false;
  bool waitForConfirmRelease = false;
};
#endif
