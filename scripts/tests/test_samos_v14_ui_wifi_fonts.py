"""SamOS v1.4 UI/Wi-Fi/font fixes (source-level regression checks).

Covers: control-center clock ghosting + screenshot tile, status icons only
when connected, saved-Wi-Fi auto-connect entry points, system/reader font
separation, and the Settings power row (no standby-now, renamed power-off).
"""

import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def read(rel):
    return (ROOT / rel).read_text(encoding="utf-8")


class SamOsV14Test(unittest.TestCase):
    def test_control_center_clock_and_screenshot(self):
        panel = read("src/activities/util/FrontlightPanelActivity.cpp")
        # Panel suppresses the header clock it would otherwise double, and
        # open/close use a cleaning waveform instead of FAST differential.
        self.assertIn("/*showClock=*/false", panel)
        self.assertIn("defined(SAMOS_PRODUCT)", panel)
        self.assertIn("promoteNextRefresh(HalDisplay::HALF_REFRESH)", panel)
        # Screenshot tile arms the deferred capture and closes the panel.
        self.assertIn("Tile::Screenshot", panel)
        self.assertIn("ScreenshotUtil::requestDeferredScreenshot();", panel)

        manager = read("src/activities/ActivityManager.cpp")
        # Capture happens after the pop, once the page underneath repainted.
        consume = manager.index("consumeDeferredScreenshot()")
        self.assertLess(manager.index("while (pendingAction.load()"), consume)
        self.assertIn("requestUpdateAndWait();", manager[consume:])
        self.assertIn("messageFeedback=*/true", manager[consume:])

        shot = read("src/util/ScreenshotUtil.cpp")
        # Date/time filename with a probed sequence number (no overwrite),
        # feedback drawn after saving over a stored/restored frame.
        self.assertIn('"%04d%02d%02d-%02d%02d%02d"', shot)
        self.assertIn('"%.*s-%03d.bmp"', shot)
        self.assertIn("Storage.exists(filename)", shot)
        self.assertLess(shot.index("saveFramebufferAsBmp(filename"),
                        shot.index("STR_SAM_SCREENSHOT_SAVED"))
        self.assertIn("storeBwBuffer()", shot)
        self.assertIn("restoreBwBuffer()", shot)

    def test_status_icons_only_when_connected(self):
        home = read("src/activities/home/InxRecentActivity.cpp")
        status = home[home.index("void InxRecentActivity::drawSamStatus"):]
        status = status[:status.index("void InxRecentActivity::drawSamClock")]
        self.assertIn("const bool wifiConnected = state >= 2;", status)
        self.assertIn("if (wifiConnected) {", status)
        self.assertNotIn("drawLine(r.x - 2", status)  # no off slash icon
        self.assertIn("if (bleinput::isConnected()) {", status)

    def test_saved_wifi_auto_connects(self):
        settings = read("src/activities/settings/SettingsActivity.cpp")
        self.assertIn("WifiSelectionActivity>(renderer, mappedInput, true)", settings)
        home = read("src/activities/home/InxRecentActivity.cpp")
        self.assertIn("startActivityForResultWith<WifiSelectionActivity>", home)
        self.assertIn("/*autoConnect=*/true", home)
        wifi = read("src/activities/network/WifiSelectionActivity.cpp")
        # Manual rescans keep the caller's auto-connect intent.
        self.assertGreaterEqual(wifi.count("startWifiScan(allowAutoConnect)"), 3)
        self.assertIn("tryNextSavedNetworkFromScan()", wifi)

    def test_system_and_reader_fonts_are_separate(self):
        sd = read("src/SdCardFontSystem.cpp")
        # Reader SD/TTF loads must not rewrite UI bindings on SamOS, and
        # unloading must not clear the system fallback (all-boxes UI).
        self.assertGreaterEqual(sd.count("#ifdef SAMOS_PRODUCT"), 2)
        self.assertIn("!defined(SAMOS_PRODUCT)\n  // SamOS keeps its system-UI fallback", sd)
        manager = read("lib/EpdFont/SdCardFontManager.cpp")
        self.assertIn("#ifndef SAMOS_PRODUCT", manager)
        main = read("src/main.cpp")
        # Built-in reader face gets alternate-subset fallbacks for missing
        # glyphs instead of boxes.
        self.assertIn("setFallbackFont(NOTOSANS_12_FONT_ID, sam::SAM_SERIF_UI_12_FONT_ID", main)

    def test_settings_power_row(self):
        settings = read("src/activities/settings/SettingsActivity.cpp")
        self.assertNotIn("SamStandbyNow", settings)
        self.assertIn("SettingAction::SamPowerOff", settings)
        self.assertIn("confirmPowerOff();", settings)  # confirmation kept
        zh = read("lib/I18n/translations/chinese-tw.yaml")
        self.assertIn('STR_SAM_POWER_OFF_NOW: "關機"', zh)
        self.assertIn('STR_RICKY_STANDBY_NOW: "立即待機"', zh)  # panel tile
        panel = read("src/activities/util/FrontlightPanelActivity.cpp")
        self.assertIn("Tile::Standby", panel)


if __name__ == "__main__":
    unittest.main()
