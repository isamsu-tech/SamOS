/* 番茄鐘狀態機：專注/短休息/長休息、暫停/繼續/重置/跳過。
 * 時間由呼叫端以單調毫秒注入（esp_timer_get_time()/1000 或 host 時鐘），
 * 震動/聲音/畫面更新一律經 callback 抽象，本模組不驅動 GPIO。純 C。 */
#ifndef EXTRA_POMODORO_H
#define EXTRA_POMODORO_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    EXTRA_POMO_IDLE = 0, /* 未開始/已重置 */
    EXTRA_POMO_FOCUS,
    EXTRA_POMO_SHORT_BREAK,
    EXTRA_POMO_LONG_BREAK,
    EXTRA_POMO_PAUSED,   /* 暫停中，paused_from 記錄原階段 */
    EXTRA_POMO_DONE,     /* 全部循環完成 */
} extra_pomo_state_t;

typedef enum {
    EXTRA_POMO_EVENT_PHASE_STARTED = 0,
    EXTRA_POMO_EVENT_PHASE_FINISHED, /* UI 應震動提醒（見 vibrate_pattern） */
    EXTRA_POMO_EVENT_CYCLE_COMPLETED,
    EXTRA_POMO_EVENT_ALL_DONE,
    EXTRA_POMO_EVENT_PAUSED,
    EXTRA_POMO_EVENT_RESUMED,
} extra_pomo_event_t;

/* 結束提醒方式（使用者可選）：震動、聲音、或兩者。聲音經 audio_app/buzzer
 * 播放由協調者/UI 層接線，本模組只發事件、不直接驅動 GPIO 或音訊。 */
typedef enum {
    EXTRA_POMO_ALERT_VIBRATE = 0, /* 只震動（預設） */
    EXTRA_POMO_ALERT_SOUND,       /* 只聲音 */
    EXTRA_POMO_ALERT_BOTH,        /* 震動+聲音 */
} extra_pomo_alert_mode_t;

/* 建議震動模式（由 board/UI 層實作，如馬達 GPIO PWM 時序）：
 * FOCUS_DONE=長震兩次、BREAK_DONE=短震三次、ALL_DONE=長震三次。 */
typedef enum {
    EXTRA_POMO_VIBRATE_NONE = 0,
    EXTRA_POMO_VIBRATE_FOCUS_DONE,
    EXTRA_POMO_VIBRATE_BREAK_DONE,
    EXTRA_POMO_VIBRATE_ALL_DONE,
} extra_pomo_vibrate_t;

/* 建議提示音（由 audio_app/buzzer 實作，如短嗶聲序列）：
 * FOCUS_DONE=兩聲、BREAK_DONE=一聲、ALL_DONE=三聲上升音。 */
typedef enum {
    EXTRA_POMO_SOUND_NONE = 0,
    EXTRA_POMO_SOUND_FOCUS_DONE,
    EXTRA_POMO_SOUND_BREAK_DONE,
    EXTRA_POMO_SOUND_ALL_DONE,
} extra_pomo_sound_t;

/* UI 可輸入/持久化的分鐘與輪數範圍（單一來源）：介面、數字鍵盤、
 * 持久化驗證與下方狀態機夾限都必須涵蓋這些值，否則使用者設的值會被
 * 默默夾短、顯示與實際運行不一致（長休息曾 UI 上限 180 分、狀態機
 * 只到 120 分）。 */
#define EXTRA_POMO_FOCUS_MINUTES_MIN 1
#define EXTRA_POMO_FOCUS_MINUTES_MAX 180
#define EXTRA_POMO_SHORT_MINUTES_MIN 1
#define EXTRA_POMO_SHORT_MINUTES_MAX 90
#define EXTRA_POMO_LONG_MINUTES_MIN 1
#define EXTRA_POMO_LONG_MINUTES_MAX 180
#define EXTRA_POMO_CYCLES_MIN 1
#define EXTRA_POMO_CYCLES_MAX 12

typedef struct {
    uint32_t focus_sec;          /* 預設 25*60，範圍 60..180*60 */
    uint32_t short_break_sec;    /* 預設 5*60，範圍 30..90*60 */
    uint32_t long_break_sec;     /* 預設 15*60，範圍 60..180*60 */
    uint32_t cycles_before_long; /* 預設 4，範圍 1..12 */
    uint32_t total_cycles;       /* 0=無限循環；>0 完成後 DONE */
    extra_pomo_alert_mode_t alert_mode; /* 結束提醒：震動/聲音/兩者 */
} extra_pomo_config_t;

typedef struct extra_pomodoro extra_pomodoro_t;
/* callback 同時帶 vibrate 與 sound：依 config.alert_mode，
 * 不啟用的通道為 *_NONE，UI 只需執行非 NONE 者（震動走馬達、聲音走 audio_app）。 */
typedef void (*extra_pomo_callback_t)(void *user, extra_pomo_event_t event,
                                      extra_pomo_state_t phase,
                                      extra_pomo_vibrate_t vibrate,
                                      extra_pomo_sound_t sound,
                                      uint32_t completed_cycles);

extra_pomo_config_t extra_pomo_default_config(void);
/* 設定值自動夾限至合理範圍。cb 可為 NULL。 */
extra_pomodoro_t *extra_pomo_create(const extra_pomo_config_t *config,
                                    extra_pomo_callback_t cb, void *user);
void extra_pomo_destroy(extra_pomodoro_t *p);
void extra_pomo_set_config(extra_pomodoro_t *p, const extra_pomo_config_t *config);
extra_pomo_config_t extra_pomo_get_config(const extra_pomodoro_t *p);

void extra_pomo_start(extra_pomodoro_t *p, int64_t now_ms);  /* IDLE/DONE -> idle 階段（預設 FOCUS） */
/* IDLE/DONE 時選擇下一個要開始的階段（FOCUS/SHORT_BREAK/LONG_BREAK），
 * 供 UI 的專注/休息切換；回到 IDLE，remaining 顯示該階段時長。 */
void extra_pomo_set_idle_phase(extra_pomodoro_t *p, extra_pomo_state_t phase);
void extra_pomo_pause(extra_pomodoro_t *p, int64_t now_ms);
void extra_pomo_resume(extra_pomodoro_t *p, int64_t now_ms);
void extra_pomo_reset(extra_pomodoro_t *p);                  /* -> IDLE，清循環數 */
void extra_pomo_skip(extra_pomodoro_t *p, int64_t now_ms);   /* 跳至下一階段 */
/* 週期呼叫（建議每 250ms~1s，E-ink 顯示每分鐘或每 10 秒刷新即可）：
 * 到期自動轉換階段並觸發 callback。休眠喚醒後以新 now_ms 呼叫即可追趕，
 * 但只觸發一次完成事件（不連環跳多階段）。 */
void extra_pomo_tick(extra_pomodoro_t *p, int64_t now_ms);
extra_pomo_state_t extra_pomo_state(const extra_pomodoro_t *p);
extra_pomo_state_t extra_pomo_current_phase(const extra_pomodoro_t *p); /* PAUSED 回原階段，IDLE 回 idle 階段，DONE 回 FOCUS */
uint32_t extra_pomo_remaining_sec(const extra_pomodoro_t *p, int64_t now_ms);
uint32_t extra_pomo_completed_cycles(const extra_pomodoro_t *p);
/* 設定序列化（存 SD/NVS 由 UI 決定）： "POMO1 focus short long before total alert"（alert 0=震動 1=聲音 2=兩者，舊格式缺 alert 視為震動） */
bool extra_pomo_config_serialize(const extra_pomo_config_t *c, char *buf, size_t len);
bool extra_pomo_config_deserialize(const char *buf, extra_pomo_config_t *out);

#ifdef __cplusplus
}
#endif
#endif
