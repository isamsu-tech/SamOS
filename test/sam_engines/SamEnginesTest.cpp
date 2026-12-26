// SamOS stage 4 host tests: Zhuyin IME, ZhConvert, Pomodoro state machine.
#include <gtest/gtest.h>

#include <cstdlib>
#include <cstring>
#include <string>

#include "ZhConvert.h"
#include "ZhuyinIme.h"
#include "extra_pomodoro.h"

TEST(SamZhuyin, BuiltinCandidates) {
  uint8_t codes[24];
  size_t len = 0;
  ASSERT_TRUE(zhuyin_parse_text("ㄋㄧˇㄏㄠˇ", codes, sizeof(codes), &len));
  auto* result = static_cast<zhuyin_result_t*>(malloc(sizeof(zhuyin_result_t)));
  ASSERT_NE(result, nullptr);
  ASSERT_TRUE(zhuyin_candidates(codes, len, 0, result));
  ASSERT_GT(result->count, 0U);
  EXPECT_EQ(std::string(result->items[0].text), "你好");
  EXPECT_EQ(result->items[0].consume, len);
  free(result);
}

TEST(SamZhuyin, BufferLexiconAndPaging) {
  const char* tsv = "# test\nㄋㄧˇ ㄏㄠˇ\t你好\t100\nㄋㄧˇ\t你\t90\nㄋㄧˇ\t妳\t80\n";
  char* buffer = static_cast<char*>(malloc(strlen(tsv) + 1));
  memcpy(buffer, tsv, strlen(tsv) + 1);
  ASSERT_TRUE(zhuyin_load_dictionary_buffer(buffer, strlen(tsv)));
  EXPECT_EQ(zhuyin_dictionary_entries(), 3U);
  uint8_t codes[24];
  size_t len = 0;
  ASSERT_TRUE(zhuyin_parse_text("ㄋㄧˇ", codes, sizeof(codes), &len));
  auto* result = static_cast<zhuyin_result_t*>(malloc(sizeof(zhuyin_result_t)));
  ASSERT_TRUE(zhuyin_candidates(codes, len, 0, result));
  ASSERT_GT(result->count, 0U);
  EXPECT_EQ(std::string(result->items[0].text), "你");
  free(result);
  zhuyin_release_dictionary();
  EXPECT_FALSE(zhuyin_dictionary_loaded());
}

TEST(SamZhuyin, UnrenderableCandidatesSortLast) {
  // 拺 scores highest but the (fake) UI font cannot draw it: it must fall
  // behind every renderable candidate instead of occupying the front row.
  const char* tsv = "ㄘㄜˋ\t拺\t100\nㄘㄜˋ\t測\t90\nㄘㄜˋ\t策\t80\n";
  char* buffer = static_cast<char*>(malloc(strlen(tsv) + 1));
  memcpy(buffer, tsv, strlen(tsv) + 1);
  ASSERT_TRUE(zhuyin_load_dictionary_buffer(buffer, strlen(tsv)));
  zhuyin_set_renderable_check(
      [](void*, const char* text, size_t len) { return !(len == 3 && memcmp(text, "拺", 3) == 0); }, nullptr);
  uint8_t codes[24];
  size_t len = 0;
  ASSERT_TRUE(zhuyin_parse_text("ㄘㄜˋ", codes, sizeof(codes), &len));
  auto* result = static_cast<zhuyin_result_t*>(malloc(sizeof(zhuyin_result_t)));
  ASSERT_NE(result, nullptr);
  ASSERT_TRUE(zhuyin_candidates(codes, len, 0, result));
  ASSERT_GE(result->count, 3U);
  EXPECT_EQ(std::string(result->items[0].text), "測");
  EXPECT_EQ(std::string(result->items[1].text), "策");
  size_t boxPos = result->count;
  for (size_t i = 0; i < result->count; ++i) {
    if (std::string(result->items[i].text) == "拺") boxPos = i;
  }
  EXPECT_GE(boxPos, 2U);
  free(result);
  zhuyin_set_renderable_check(nullptr, nullptr);
  zhuyin_release_dictionary();
}

TEST(SamZhConvert, BuiltinPhrasesAndMode) {
  char text[] = "头发和干杯，皇后在里面看书";
  zh_convert_utf8_inplace(text, strlen(text), ZH_CONVERT_TO_TRADITIONAL);
  EXPECT_EQ(std::string(text), "頭髮和乾杯，皇后在裡面看書");
  char back[] = "頭髮和乾杯，皇后在裡面看書";
  zh_convert_utf8_inplace(back, strlen(back), ZH_CONVERT_TO_SIMPLIFIED);
  EXPECT_EQ(std::string(back), "头发和干杯，皇后在里面看书");
  zh_convert_set_mode(ZH_CONVERT_TO_TRADITIONAL);
  EXPECT_EQ(zh_convert_get_mode(), ZH_CONVERT_TO_TRADITIONAL);
  zh_convert_set_mode(ZH_CONVERT_OFF);
}

TEST(SamZhConvert, LoadTableFromBuffer) {
  const char* table = "软件\t軟體\n鼠标\t滑鼠\n";
  char* buffer = static_cast<char*>(malloc(strlen(table) + 1));
  memcpy(buffer, table, strlen(table) + 1);
  ASSERT_TRUE(zh_convert_load_table(ZH_TABLE_S2T_PHRASES, buffer, strlen(table)));
  char* converted = zh_convert_utf8_dup("软件和鼠标", strlen("软件和鼠标"), ZH_CONVERT_TO_TRADITIONAL, nullptr);
  ASSERT_NE(converted, nullptr);
  EXPECT_EQ(std::string(converted), "軟體和滑鼠");
  free(converted);
  zh_convert_unload_sd();
}

TEST(SamPomodoro, CycleAndAlertModes) {
  extra_pomo_config_t config = extra_pomo_default_config();
  config.focus_sec = 60;
  config.short_break_sec = 30;
  config.long_break_sec = 90;
  config.cycles_before_long = 2;
  config.total_cycles = 2;
  config.alert_mode = EXTRA_POMO_ALERT_BOTH;
  struct Events {
    int finished = 0;
    int allDone = 0;
    extra_pomo_vibrate_t lastVibrate = EXTRA_POMO_VIBRATE_NONE;
    extra_pomo_sound_t lastSound = EXTRA_POMO_SOUND_NONE;
  } events;
  auto callback = [](void* user, extra_pomo_event_t event, extra_pomo_state_t, extra_pomo_vibrate_t vibrate,
                     extra_pomo_sound_t sound, uint32_t) {
    auto* e = static_cast<Events*>(user);
    if (event == EXTRA_POMO_EVENT_PHASE_FINISHED) e->finished++;
    if (event == EXTRA_POMO_EVENT_ALL_DONE) e->allDone++;
    if (vibrate != EXTRA_POMO_VIBRATE_NONE) e->lastVibrate = vibrate;
    if (sound != EXTRA_POMO_SOUND_NONE) e->lastSound = sound;
  };
  extra_pomodoro_t* pomo = extra_pomo_create(&config, callback, &events);
  ASSERT_NE(pomo, nullptr);
  extra_pomo_start(pomo, 0);
  EXPECT_EQ(extra_pomo_state(pomo), EXTRA_POMO_FOCUS);
  EXPECT_EQ(extra_pomo_remaining_sec(pomo, 0), 60U);
  extra_pomo_tick(pomo, 61'000);
  EXPECT_EQ(extra_pomo_state(pomo), EXTRA_POMO_SHORT_BREAK);
  EXPECT_EQ(events.lastVibrate, EXTRA_POMO_VIBRATE_FOCUS_DONE);
  EXPECT_EQ(events.lastSound, EXTRA_POMO_SOUND_FOCUS_DONE);
  extra_pomo_pause(pomo, 62'000);
  EXPECT_EQ(extra_pomo_state(pomo), EXTRA_POMO_PAUSED);
  extra_pomo_resume(pomo, 100'000);
  extra_pomo_tick(pomo, 200'000);  // break ends -> focus cycle 2
  EXPECT_EQ(extra_pomo_state(pomo), EXTRA_POMO_FOCUS);
  extra_pomo_tick(pomo, 400'000);  // focus 2 ends -> all done (total_cycles=2)
  EXPECT_EQ(extra_pomo_state(pomo), EXTRA_POMO_DONE);
  EXPECT_EQ(events.allDone, 1);
  extra_pomo_destroy(pomo);
}

TEST(SamPomodoro, UiRangeBoundariesAreNotClampedShort) {
  // Every value the UI/persistence allows (focus 1-180, short 1-90,
  // long 1-180 minutes, cycles 1-12) must run at the value set. The
  // long break used to clamp 121-180 down to 120 minutes silently.
  extra_pomo_config_t config = extra_pomo_default_config();
  config.focus_sec = EXTRA_POMO_FOCUS_MINUTES_MAX * 60;
  config.short_break_sec = EXTRA_POMO_SHORT_MINUTES_MAX * 60;
  config.long_break_sec = EXTRA_POMO_LONG_MINUTES_MAX * 60;
  config.cycles_before_long = EXTRA_POMO_CYCLES_MAX;
  config.total_cycles = EXTRA_POMO_CYCLES_MAX;
  extra_pomodoro_t* pomo = extra_pomo_create(&config, nullptr, nullptr);
  ASSERT_NE(pomo, nullptr);
  const extra_pomo_config_t stored = extra_pomo_get_config(pomo);
  EXPECT_EQ(stored.focus_sec, 180U * 60U);
  EXPECT_EQ(stored.short_break_sec, 90U * 60U);
  EXPECT_EQ(stored.long_break_sec, 180U * 60U);
  EXPECT_EQ(stored.cycles_before_long, 12U);
  // Largest enterable long break starts at that value, not 120:00.
  extra_pomo_set_idle_phase(pomo, EXTRA_POMO_LONG_BREAK);
  EXPECT_EQ(extra_pomo_remaining_sec(pomo, 0), 180U * 60U);
  extra_pomo_start(pomo, 0);
  EXPECT_EQ(extra_pomo_state(pomo), EXTRA_POMO_LONG_BREAK);
  EXPECT_EQ(extra_pomo_remaining_sec(pomo, 0), 180U * 60U);
  extra_pomo_destroy(pomo);

  // Minimum enterable values likewise survive.
  config.focus_sec = EXTRA_POMO_FOCUS_MINUTES_MIN * 60;
  config.short_break_sec = EXTRA_POMO_SHORT_MINUTES_MIN * 60;
  config.long_break_sec = EXTRA_POMO_LONG_MINUTES_MIN * 60;
  config.cycles_before_long = EXTRA_POMO_CYCLES_MIN;
  pomo = extra_pomo_create(&config, nullptr, nullptr);
  ASSERT_NE(pomo, nullptr);
  const extra_pomo_config_t storedMin = extra_pomo_get_config(pomo);
  EXPECT_EQ(storedMin.focus_sec, 60U);
  EXPECT_EQ(storedMin.short_break_sec, 60U);
  EXPECT_EQ(storedMin.long_break_sec, 60U);
  EXPECT_EQ(storedMin.cycles_before_long, 1U);
  extra_pomo_destroy(pomo);
}
