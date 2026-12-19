#ifdef SAMOS_PRODUCT
#include "SamWebDavSettingsActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>
#include <time.h>

#include <cstdio>

#include "MappedInputManager.h"
#include "SamWebDavSyncActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "sam/SamProgressSync.h"
#include "sam/SamWebDavStore.h"

namespace fui = freeink::ui;

namespace {
enum Row { RowServer, RowUsername, RowPassword, RowSyncNow, RowLastSync };
const StrId kRowNames[SamWebDavSettingsActivity::MENU_ITEMS] = {StrId::STR_SAM_WEBDAV_SERVER, StrId::STR_USERNAME,
                                                               StrId::STR_PASSWORD, StrId::STR_SAM_WEBDAV_SYNC_NOW,
                                                               StrId::STR_SAM_WEBDAV_LAST_SYNC};
}  // namespace

SamWebDavSettingsActivity::SamWebDavSettingsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiListActivity("SamWebDavSettings", renderer, mappedInput) {
  for (int i = 0; i < MENU_ITEMS; i++) {
    rowItems_[i].label = I18N.get(kRowNames[i]);
    rowItems_[i].actionValue = static_cast<int16_t>(i);
  }
}

void SamWebDavSettingsActivity::onEnter() {
  SAM_WEBDAV_STORE.ensureLoaded();
  UiListActivity::onEnter();
}

const char* SamWebDavSettingsActivity::headerTitle() const { return tr(STR_SAM_WEBDAV_SYNC); }

void SamWebDavSettingsActivity::activateIndex(const int index) {
  app.clearTapFlash();
  switch (index) {
    case RowServer: {
      const std::string current = SAM_WEBDAV_STORE.getServerUrl();
      startActivityForResultWith<KeyboardEntryActivity>(
          [this](const ActivityResult& result) {
            if (!result.isCancelled) {
              const auto& kb = std::get<KeyboardResult>(result.data);
              SAM_WEBDAV_STORE.setServerUrl(kb.text == "https://" || kb.text == "http://" ? "" : kb.text);
              SAM_WEBDAV_STORE.saveToFile();
            }
            requestUpdate();
          },
          tr(STR_SAM_WEBDAV_SERVER), current.empty() ? "https://" : current, 160, InputType::Url);
      break;
    }
    case RowUsername:
      startActivityForResultWith<KeyboardEntryActivity>(
          [this](const ActivityResult& result) {
            if (!result.isCancelled) {
              const auto& kb = std::get<KeyboardResult>(result.data);
              SAM_WEBDAV_STORE.setCredentials(kb.text, SAM_WEBDAV_STORE.getPassword());
              SAM_WEBDAV_STORE.saveToFile();
            }
            requestUpdate();
          },
          tr(STR_USERNAME), SAM_WEBDAV_STORE.getUsername(), 64, InputType::Text);
      break;
    case RowPassword:
      startActivityForResultWith<KeyboardEntryActivity>(
          [this](const ActivityResult& result) {
            if (!result.isCancelled) {
              const auto& kb = std::get<KeyboardResult>(result.data);
              SAM_WEBDAV_STORE.setCredentials(SAM_WEBDAV_STORE.getUsername(), kb.text);
              SAM_WEBDAV_STORE.saveToFile();
            }
            requestUpdate();
          },
          tr(STR_PASSWORD), SAM_WEBDAV_STORE.getPassword(), 64, InputType::Password);
      break;
    case RowSyncNow:
      startActivityForResultWith<SamWebDavSyncActivity>([this](const ActivityResult&) { requestUpdate(); });
      break;
    default:
      break;
  }
}

void SamWebDavSettingsActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  screen.setContentMarginFromScreen(fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0,
                                                static_cast<int16_t>(metrics.buttonHintsHeight), 0});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  rowValues_[RowServer] = SAM_WEBDAV_STORE.getServerUrl().empty() ? tr(STR_NOT_SET) : SAM_WEBDAV_STORE.getServerUrl();
  rowValues_[RowUsername] = SAM_WEBDAV_STORE.getUsername().empty() ? tr(STR_NOT_SET) : SAM_WEBDAV_STORE.getUsername();
  rowValues_[RowPassword] = SAM_WEBDAV_STORE.getPassword().empty() ? tr(STR_NOT_SET) : "******";
  rowValues_[RowSyncNow] = SAM_WEBDAV_STORE.isConfigured() ? "" : tr(STR_NOT_SET);
  const uint32_t lastSync = sam::progress_sync::lastSyncAt();
  if (lastSync == 0) {
    rowValues_[RowLastSync] = tr(STR_SAM_WEBDAV_NEVER);
  } else {
    const time_t when = static_cast<time_t>(lastSync);
    std::tm local{};
    localtime_r(&when, &local);
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d %02d:%02d", local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
             local.tm_hour, local.tm_min);
    rowValues_[RowLastSync] = buffer;
  }
  for (int i = 0; i < MENU_ITEMS; i++) {
    rowItems_[i].value = rowValues_[i].empty() ? nullptr : rowValues_[i].c_str();
  }

  fui::ListProps props;
  props.items = rowItems_;
  props.count = static_cast<uint16_t>(MENU_ITEMS);
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;
  props.valueInset = 8;
  if (SETTINGS.uiTheme != CrossPointSettings::INX) {
    props.labelText = screen.theme().smallText;
    props.labelText.maxLines = 2;
  }
  syncListViewport(screen, props);
  screen.list(props);
}
#endif  // SAMOS_PRODUCT
