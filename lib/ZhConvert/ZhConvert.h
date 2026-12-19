/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 * 中文：閱讀器簡繁轉換引擎。顯示層即時轉換，不修改書檔；詞組最長匹配
 * 優先於單字對照（頭髮/乾杯類消歧）。內建表保底，SD 卡可放 OpenCC
 * 字典文字檔覆蓋（格式與授權見 ../README.md、../NOTICE.md）。
 * English: Reader Simplified/Traditional conversion engine. Converts at
 * display time without modifying book files; longest phrase match wins
 * over single-character mapping. Built-in tables are the fallback; SD
 * card OpenCC dictionary text files override them (see ../README.md).
 */
#pragma once
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>
#include <stdint.h>

typedef enum {
    ZH_CONVERT_OFF = 0,             ///< 原文 / Original text
    ZH_CONVERT_TO_TRADITIONAL = 1,  ///< 繁體顯示 / Show Traditional
    ZH_CONVERT_TO_SIMPLIFIED = 2,   ///< 簡體顯示 / Show Simplified
} zh_convert_mode_t;

/// SD 字典目錄（SamOS 資料包）：/samos/zhconvert/（相容 /zhconvert/）。
/// Default SD dictionary directory in the SamOS data pack.
#define ZH_CONVERT_SD_DIR "/samos/zhconvert"

typedef enum {
    ZH_TABLE_S2T_CHARS = 0,
    ZH_TABLE_S2T_PHRASES,
    ZH_TABLE_T2S_CHARS,
    ZH_TABLE_T2S_PHRASES,
} zh_convert_table_t;

/// 載入一張 OpenCC 文字字典表。blob 所有權轉移給引擎（須為
/// malloc/heap_caps 配置且 blob[len] 可寫入 NUL；引擎釋放）。
/// SamOS 由 Storage HAL 讀檔後呼叫（本韌體 SD 無 fopen 路徑）。
/// 合法表覆蓋對應內建表，缺失/損壞保留內建表。非執行緒安全。
/// Load one OpenCC text table; takes ownership of blob.
bool zh_convert_load_table(zh_convert_table_t table, char *blob, size_t len);

/// 目前顯示模式（閱讀器顯示層共用；預設原文）。
/// Active display mode shared by the reader display layer.
void zh_convert_set_mode(zh_convert_mode_t mode);
zh_convert_mode_t zh_convert_get_mode(void);

/// 釋放 SD 表，回到內建表。/ Drop SD tables, back to built-in tables.
void zh_convert_unload_sd(void);

typedef struct {
    size_t s2t_chars, s2t_phrases, t2s_chars, t2s_phrases;
    bool s2t_chars_sd, s2t_phrases_sd, t2s_chars_sd, t2s_phrases_sd;
} zh_convert_info_t;
/// 目前生效的表大小與來源，供設定頁顯示。/ Active table sizes/sources.
void zh_convert_info(zh_convert_info_t *info);

/// 原地轉換 UTF-8（len 不含 NUL），回傳被改動的詞組/單字數。只套用
/// 位元組長度相同的替換（漢字對漢字恆為 3→3），因此所有位元組偏移、
/// 塊表、進度與搜尋位置都不變；長度不同的詞組在此模式跳過，改走
/// 較短詞組或單字轉換。mode 為 OFF 時不做任何事。
/// Convert UTF-8 in place (len excludes NUL); returns replacements made.
/// Only equal-byte-length replacements apply (Han to Han is always
/// 3->3 bytes), so every byte offset, block table, progress position
/// and search hit stays valid. Unequal-length phrases are skipped here
/// in favour of shorter phrases or character conversion.
size_t zh_convert_utf8_inplace(char *utf8, size_t len,
                               zh_convert_mode_t mode);

/// 轉換為新分配的 NUL 結尾 UTF-8（呼叫方 free），套用全部詞組含
/// 長度不同者。out_len 可為 NULL。分配失敗回傳 NULL。
/// Convert into a newly allocated NUL-terminated UTF-8 string (caller
/// frees), applying every phrase including unequal-length ones.
/// out_len may be NULL. NULL on allocation failure.
char *zh_convert_utf8_dup(const char *utf8, size_t len,
                          zh_convert_mode_t mode, size_t *out_len);

#ifdef __cplusplus
}
#endif
