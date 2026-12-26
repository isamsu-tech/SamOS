/* SPDX-License-Identifier: Apache-2.0
 * 繁體注音（大千式）組字引擎：音節解析、候選選字、SD 詞庫載入。
 * Traditional Chinese Zhuyin (Dachen layout) composition engine:
 * syllable parsing, candidates and SD-card dictionary loading.
 *
 * 詞庫方案 / Dictionary plan:
 *  - 內建常用單字/詞組表保底（zhuyin_builtin.h，自行整理，見 README）。
 *  - SD 卡精簡詞庫（McBopomofo，MIT）放 ZHUYIN_SD_PATH，缺失/損壞時
 *    自動降級為內建表，不影響輸入。格式見 README.md 與 tools/ 轉換器。
 */
#pragma once
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>
#include <stdint.h>

#define ZHUYIN_RAW_MAX 24        /* 一次組字最多注音符號數 / max symbols per composition */
#define ZHUYIN_CANDIDATES 24     /* 每批候選數，與 ui_ime 一致 / candidates per page */
#define ZHUYIN_TEXT_MAX 64       /* 候選文字上限（位元組）/ candidate text byte cap */
#define ZHUYIN_READING_MAX 96    /* 候選讀音顯示上限 / candidate reading byte cap */
#define ZHUYIN_SD_PATH "/sdcard/.kiikoread/zhuyin.tsv"
#define ZHUYIN_SD_PATH_ALT "/sdcard/zhuyin.tsv"

/* 符號編碼 / Symbol codes stored in the raw composition buffer:
 * 1..37  ㄅㄆㄇㄈㄉㄊㄋㄌㄍㄎㄏㄐㄑㄒㄓㄔㄕㄖㄗㄘㄙㄚㄛㄜㄝㄞㄟㄠㄡㄢㄣㄤㄥㄦㄧㄨㄩ
 * 38..42 聲調 ˉ(1) ˊ(2) ˇ(3) ˋ(4) ˙(5)
 * 43     退格鍵（僅佈局表）/ backspace (layout table only)
 * 44     全形逗號鍵（僅佈局表）/ full-width comma (layout table only)
 */
#define ZHUYIN_CODE_TONE1 38
#define ZHUYIN_CODE_BACKSPACE 43
#define ZHUYIN_CODE_COMMA 44

typedef struct {
    char text[ZHUYIN_TEXT_MAX];
    char reading[ZHUYIN_READING_MAX]; /* 已消耗部分的注音顯示 / Zhuyin of consumed part */
    size_t consume;                   /* 消耗的符號數 / symbols consumed from raw */
} zhuyin_candidate_t;

typedef struct {
    zhuyin_candidate_t items[ZHUYIN_CANDIDATES];
    size_t count;
    bool has_more;
} zhuyin_result_t;

/* 大千式佈局 4 列 × 11 欄（0 = 空鍵）。/ Dachen layout, 4 rows x 11 cols (0 = empty).
 * 列1: ㄅ ㄉ ˇ ˋ ㄓ ˊ ˙ ㄚ ㄞ ㄢ ㄦ
 * 列2: ㄆ ㄊ ㄍ ㄐ ㄔ ㄗ ㄧ ㄛ ㄟ ㄣ ˉ
 * 列3: ㄇ ㄋ ㄎ ㄑ ㄕ ㄘ ㄨ ㄜ ㄠ ㄤ ，
 * 列4: ㄈ ㄌ ㄏ ㄒ ㄖ ㄙ ㄩ ㄝ ㄡ ㄥ ⌫
 */
extern const uint8_t zhuyin_dachen_rows[4][11];

/* 編碼 -> UTF-8 標籤（聲調/退格/逗號亦可）；無效回 NULL。 */
const char *zhuyin_symbol_utf8(uint8_t code);
bool zhuyin_is_tone(uint8_t code);
/* 解析一個 UTF-8 注音符號/聲調，回編碼（0=無法辨識），bytes 回消耗位元組。 */
uint8_t zhuyin_code_for_utf8(const char *text, size_t *bytes);
/* 解析注音字串（如 "ㄋㄧˇㄏㄠˇ"，空白忽略）為編碼序列。 */
bool zhuyin_parse_text(const char *utf8, uint8_t *codes, size_t cap, size_t *len);
/* 編碼序列 -> 顯示字串，音節間加空白（如 "ㄋㄧˇ ㄏㄠˇ"）。回寫入位元組數。 */
size_t zhuyin_format(const uint8_t *codes, size_t len, char *out, size_t cap);

/* 候選查詢：codes 為原始組字編碼；skip 為候選偏移（分頁，每批 24）。
 * 未標聲調 = 任意聲調；最後音節未打完（只有聲母/介音）以字首比對；
 * 詞組優先於單字，完整消耗優先於部分消耗。無候選時回 true 且 count=0；
 * 編碼無效回 false。結果由呼叫方放 PSRAM（與 ui_ime 相同約定）。
 */
bool zhuyin_candidates(const uint8_t *codes, size_t len, size_t skip, zhuyin_result_t *out);

/* 顯示覆蓋檢查 / Renderability check: the UI registers a callback that
 * reports whether a candidate's text (not NUL-terminated, len bytes) can
 * actually be drawn with the current UI font chain. Candidates that fail
 * (they would render as missing-glyph boxes, e.g. rare characters outside
 * the UI font subset) sort after every renderable candidate -- before
 * paging, so they never occupy the front row while a readable candidate
 * exists on a later page. Relative order inside each group is the usual
 * consume/whole/exact/tone/score ranking. Passing NULL clears the check
 * and restores the plain ranking. The callback runs once per matched
 * entry during zhuyin_candidates(). */
typedef bool (*zhuyin_renderable_fn)(void *ctx, const char *text, size_t len);
void zhuyin_set_renderable_check(zhuyin_renderable_fn fn, void *ctx);

/* SD 詞庫：解析 TSV 詞庫（格式見 SamOS 資料包說明）。buffer 所有權
 * 轉移給引擎（須為 malloc/heap_caps 配置，引擎釋放）；失敗回 false
 * 並保持內建表可用。重複載入會先釋放舊詞庫。SamOS 由 Storage HAL
 * 讀檔後呼叫此函式（本韌體 SD 無 fopen 路徑）。 */
bool zhuyin_load_dictionary_buffer(char *buffer, size_t size);
bool zhuyin_dictionary_loaded(void);
size_t zhuyin_dictionary_entries(void);
/* 釋放 SD 詞庫（內建表不受影響）。鍵盤退出時呼叫以還 PSRAM。 */
void zhuyin_release_dictionary(void);

#ifdef __cplusplus
}
#endif
