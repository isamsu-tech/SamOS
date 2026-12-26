/* SPDX-License-Identifier: Apache-2.0
 * 繁體注音組字引擎：音節解析（聲母/介音/韻母/聲調）、候選排序與分頁、
 * SD 詞庫（McBopomofo 精簡 TSV）載入；無詞庫時降級內建常用字表。
 * Zhuyin composition engine: syllable parsing, ranked/paged candidates and
 * SD dictionary loading with a built-in fallback table.
 */
#include "ZhuyinIme.h"
#include "zhuyin_builtin.h"
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_SYLLABLES 8
#define MAX_MATCHES 2048
#define DICT_MAX_BYTES (8u * 1024u * 1024u)
#define DICT_MAX_ENTRIES 200000u

/* 編碼 1..37 對應符號 / Symbols for codes 1..37 */
static const char *const k_symbols[] = {
    NULL,
    "ㄅ", "ㄆ", "ㄇ", "ㄈ", "ㄉ", "ㄊ", "ㄋ", "ㄌ", "ㄍ", "ㄎ", "ㄏ",
    "ㄐ", "ㄑ", "ㄒ", "ㄓ", "ㄔ", "ㄕ", "ㄖ", "ㄗ", "ㄘ", "ㄙ",
    "ㄚ", "ㄛ", "ㄜ", "ㄝ", "ㄞ", "ㄟ", "ㄠ", "ㄡ", "ㄢ", "ㄣ", "ㄤ", "ㄥ", "ㄦ",
    "ㄧ", "ㄨ", "ㄩ",
};
static const char *const k_tones[] = {NULL, "ˉ", "ˊ", "ˇ", "ˋ", "˙"};

/* 編碼 -> 類別：0 聲母(1..21) 1 韻母(22..34) 2 介音(35..37) / category */
static int code_category(uint8_t code) {
    if (code >= 1 && code <= 21) return 0;
    if (code >= 22 && code <= 34) return 1;
    if (code >= 35 && code <= 37) return 2;
    return -1;
}

const uint8_t zhuyin_dachen_rows[4][11] = {
    /* ㄅ ㄉ ˇ  ˋ  ㄓ ˊ  ˙  ㄚ ㄞ ㄢ ㄦ */
    {1, 5, 40, 41, 15, 39, 42, 22, 26, 30, 34},
    /* ㄆ ㄊ ㄍ ㄐ ㄔ ㄗ ㄧ ㄛ ㄟ ㄣ ˉ */
    {2, 6, 9, 12, 16, 19, 35, 23, 27, 31, 38},
    /* ㄇ ㄋ ㄎ ㄑ ㄕ ㄘ ㄨ ㄜ ㄠ ㄤ ， */
    {3, 7, 10, 13, 17, 20, 36, 24, 28, 32, ZHUYIN_CODE_COMMA},
    /* ㄈ ㄌ ㄏ ㄒ ㄖ ㄙ ㄩ ㄝ ㄡ ㄥ ⌫ */
    {4, 8, 11, 14, 18, 21, 37, 25, 29, 33, ZHUYIN_CODE_BACKSPACE},
};

const char *zhuyin_symbol_utf8(uint8_t code) {
    if (code >= 1 && code <= 37) return k_symbols[code];
    if (code >= ZHUYIN_CODE_TONE1 && code <= ZHUYIN_CODE_TONE1 + 4)
        return k_tones[code - ZHUYIN_CODE_TONE1 + 1];
    if (code == ZHUYIN_CODE_BACKSPACE) return "⌫";
    if (code == ZHUYIN_CODE_COMMA) return "，";
    return NULL;
}

bool zhuyin_is_tone(uint8_t code) {
    return code >= ZHUYIN_CODE_TONE1 && code <= ZHUYIN_CODE_TONE1 + 4;
}

uint8_t zhuyin_code_for_utf8(const char *text, size_t *bytes) {
    if (bytes) *bytes = 0;
    if (!text || !text[0]) return 0;
    const unsigned char *s = (const unsigned char *)text;
    /* Bopomofo ㄅ..ㄩ is U+3105..U+3129 in code order 1..37; tones are
     * ˉ U+02C9, ˊ U+02CA, ˇ U+02C7, ˋ U+02CB, ˙ U+02D9. Decoding the
     * codepoint directly keeps SD lexicon parsing (56k lines) fast. */
    if (s[0] == 0xE3 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        uint32_t cp = ((uint32_t)(s[0] & 0x0F) << 12) |
                      ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        if (cp >= 0x3105 && cp <= 0x3129) {
            if (bytes) *bytes = 3;
            return (uint8_t)(cp - 0x3105 + 1);
        }
        return 0;
    }
    if (s[0] == 0xCB && (s[1] & 0xC0) == 0x80) {
        uint32_t cp = ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F);
        uint8_t code = cp == 0x02C9 ? 38 : cp == 0x02CA ? 39 :
                       cp == 0x02C7 ? 40 : cp == 0x02CB ? 41 :
                       cp == 0x02D9 ? 42 : 0;
        if (code && bytes) *bytes = 2;
        return code;
    }
    return 0;
}

bool zhuyin_parse_text(const char *utf8, uint8_t *codes, size_t cap, size_t *len) {
    if (!utf8 || !codes || !len) return false;
    size_t count = 0;
    for (const char *p = utf8; *p;) {
        if (*p == ' ' || *p == '\t') { ++p; continue; }
        size_t bytes = 0;
        uint8_t code = zhuyin_code_for_utf8(p, &bytes);
        if (!code || count >= cap) return false;
        codes[count++] = code;
        p += bytes;
    }
    *len = count;
    return count > 0;
}

/* 音節 / Syllable: initial/medial/final are symbol codes (0 = absent),
 * tone 0 = unspecified, 1..5 = ˉˊˇˋ˙. end = raw offset past this syllable. */
typedef struct {
    uint8_t initial, medial, final, tone;
    size_t end;
} syllable_t;

static bool parse_syllables(const uint8_t *codes, size_t len,
                            syllable_t out[MAX_SYLLABLES], size_t *count) {
    size_t i = 0, n = 0;
    while (i < len) {
        if (n >= MAX_SYLLABLES) return false;
        syllable_t s = {0, 0, 0, 0, 0};
        if (code_category(codes[i]) == 0) s.initial = codes[i++];
        if (i < len && code_category(codes[i]) == 2) s.medial = codes[i++];
        if (i < len && code_category(codes[i]) == 1) s.final = codes[i++];
        if (!s.initial && !s.medial && !s.final) return false; /* 聲調打頭等 */
        if (i < len && zhuyin_is_tone(codes[i]))
            s.tone = (uint8_t)(codes[i++] - ZHUYIN_CODE_TONE1 + 1);
        s.end = i;
        out[n++] = s;
    }
    *count = n;
    return n > 0;
}

size_t zhuyin_format(const uint8_t *codes, size_t len, char *out, size_t cap) {
    if (!out || !cap) return 0;
    out[0] = 0;
    syllable_t syllables[MAX_SYLLABLES];
    size_t count = 0;
    size_t used = 0;
    if (!codes || !parse_syllables(codes, len, syllables, &count)) {
        /* 無法解析時逐符號顯示，不遺失輸入 / fall back to per-symbol display */
        for (size_t i = 0; i < len; ++i) {
            const char *symbol = zhuyin_symbol_utf8(codes ? codes[i] : 0);
            if (!symbol) continue;
            size_t n = strlen(symbol);
            if (used + n + 1 > cap) break;
            memcpy(out + used, symbol, n + 1);
            used += n;
        }
        return used;
    }
    for (size_t i = 0; i < count; ++i) {
        const syllable_t *s = &syllables[i];
        const char *parts[4] = {
            s->initial ? k_symbols[s->initial] : "",
            s->medial ? k_symbols[s->medial] : "",
            s->final ? k_symbols[s->final] : "",
            /* 一聲不標，與一般注音顯示一致 / tone 1 stays unmarked */
            s->tone > 1 ? k_tones[s->tone] : "",
        };
        if (i && used + 2 <= cap) { out[used++] = ' '; out[used] = 0; }
        for (int p = 0; p < 4; ++p) {
            size_t n = strlen(parts[p]);
            if (used + n + 1 > cap) return used;
            memcpy(out + used, parts[p], n + 1);
            used += n;
        }
    }
    return used;
}

/* ---- 候選比對 / Candidate matching ---- */

typedef struct {
    const char *text;
    uint16_t text_len;
    int32_t score;      /* 詞頻分數，愈大愈前 / frequency score */
    uint8_t consume_syllables;
    uint8_t exact;      /* 音節成分完全吻合 / exact syllable components */
    uint8_t tone_exact; /* 聲調完全吻合 / exact tones */
    uint8_t whole;      /* 詞條長度 == 消耗音節數 / entry fully consumed */
    uint8_t renderable; /* UI 字體畫得出來（非方塊）/ drawable, not a box */
} match_t;

/* UI-registered renderability check (see ZhuyinIme.h); NULL = no check. */
static zhuyin_renderable_fn s_renderable_fn;
static void *s_renderable_ctx;

void zhuyin_set_renderable_check(zhuyin_renderable_fn fn, void *ctx) {
    s_renderable_fn = fn;
    s_renderable_ctx = fn ? ctx : NULL;
}

typedef struct {
    match_t *items;
    size_t count, cap;
    size_t total; /* 含超過 cap 未收集者 / including matches past the cap */
} matches_t;

static void matches_add(matches_t *matches, const match_t *match) {
    ++matches->total;
    if (matches->count < matches->cap) matches->items[matches->count++] = *match;
}

/* 查詢音節 q 與詞條音節 e 是否吻合；last 表示 q 為組字最後音節，
 * 未打完的成分（介音/韻母）以字首方式比對，其餘成分必須完全相同。
 * 未標聲調（q.tone==0）或詞條未標聲調（e.tone==0）視為任意聲調。 */
static bool syllable_matches(const syllable_t *q, const syllable_t *e, bool last,
                             bool *exact, bool *tone_exact) {
    if (q->initial != e->initial) {
        /* 查詢只有介音/韻母時，詞條也不得有聲母；反之亦然 */
        if (q->initial || e->initial) return false;
    }
    if (q->medial) {
        if (q->medial != e->medial) return false;
    } else if (!last && e->medial) return false;
    if (q->final) {
        if (q->final != e->final) return false;
    } else if (!last && e->final) return false;
    *exact = q->initial == e->initial && q->medial == e->medial && q->final == e->final;
    if (q->tone && e->tone && q->tone != e->tone) return false;
    *tone_exact = q->tone != 0 && q->tone == e->tone;
    return true;
}

/* 以詞條（entry 音節陣列 + 文字）比對查詢；對每個可消耗音節數 k 產生候選。
 * k == 查詢音節數時，詞條可比查詢長（詞組補全）；k < 查詢數時詞條須恰為 k。 */
static void consider_entry(matches_t *matches, const syllable_t *query, size_t query_count,
                           const syllable_t *entry, size_t entry_count,
                           const char *text, size_t text_len, int32_t score) {
    if (!entry_count || text_len == 0 || text_len >= ZHUYIN_TEXT_MAX) return;
    size_t max_k = query_count < entry_count ? query_count : entry_count;
    for (size_t k = max_k; k >= 1; --k) {
        if (k < query_count && entry_count != k) continue;
        bool exact = true, tone_exact = true, ok = true;
        for (size_t i = 0; i < k; ++i) {
            bool e_exact = false, e_tone = false;
            /* 只有「消耗到組字結尾」的最後音節才允許未打完比對 */
            bool last = (k == query_count) && (i + 1 == k);
            if (!syllable_matches(&query[i], &entry[i], last, &e_exact, &e_tone)) {
                ok = false;
                break;
            }
            exact = exact && e_exact;
            tone_exact = tone_exact && e_tone;
        }
        if (!ok) continue;
        match_t match = {
            .text = text,
            .text_len = (uint16_t)text_len,
            .score = score,
            .consume_syllables = (uint8_t)k,
            .exact = exact ? 1 : 0,
            .tone_exact = tone_exact ? 1 : 0,
            .whole = entry_count == k ? 1 : 0,
            .renderable = (!s_renderable_fn ||
                           s_renderable_fn(s_renderable_ctx, text, text_len))
                              ? 1
                              : 0,
        };
        matches_add(matches, &match);
        /* 同一詞條只取最長消耗，避免短消耗重複佔位 */
        break;
    }
}

static int match_compare(const void *a, const void *b) {
    const match_t *x = a, *y = b;
    /* 方塊字排到最後：畫不出來的候選不佔前排，可讀候選（含詞組補全）
     * 全部排完才輪到它；組內仍照下面的消耗/詞頻排序。
     * Box-rendering candidates go last, behind every readable one. */
    if (x->renderable != y->renderable)
        return (int)y->renderable - (int)x->renderable;
    if (x->consume_syllables != y->consume_syllables)
        return (int)y->consume_syllables - (int)x->consume_syllables;
    if (x->whole != y->whole) return (int)y->whole - (int)x->whole;
    if (x->exact != y->exact) return (int)y->exact - (int)x->exact;
    if (x->tone_exact != y->tone_exact) return (int)y->tone_exact - (int)x->tone_exact;
    if (x->score != y->score) return x->score < y->score ? 1 : -1;
    if (x->text_len != y->text_len) return (int)x->text_len - (int)y->text_len;
    return memcmp(x->text, y->text, x->text_len < y->text_len ? x->text_len : y->text_len);
}

/* ---- SD 詞庫 / SD dictionary ---- */

typedef struct {
    uint32_t syllables[MAX_SYLLABLES]; /* initial|medial<<8|final<<16|tone<<24 */
    const char *text;
    int32_t score;
    uint8_t count;
    uint8_t text_len;
} dict_entry_t;

static dict_entry_t *s_dict;
static size_t s_dict_count;
static char *s_dict_buffer; /* 詞條文字指向此緩衝 / entry text points into this */
/* First-syllable-initial bucket index: entry indices grouped by initial
 * code (0 = no initial, 1..21), so a candidate query scans one bucket
 * (~1/22 of the lexicon) instead of every entry. */
#define INITIAL_BUCKETS 22
static uint32_t *s_bucket_index;
static size_t s_bucket_start[INITIAL_BUCKETS + 1];

static void *dict_alloc(size_t bytes) {
#ifdef ESP_PLATFORM
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) return p;
#endif
    return malloc(bytes);
}

bool zhuyin_dictionary_loaded(void) { return s_dict != NULL; }
size_t zhuyin_dictionary_entries(void) { return s_dict_count; }

void zhuyin_release_dictionary(void) {
    free(s_dict);
    free(s_dict_buffer);
    free(s_bucket_index);
    s_dict = NULL;
    s_dict_buffer = NULL;
    s_bucket_index = NULL;
    s_dict_count = 0;
    memset(s_bucket_start, 0, sizeof(s_bucket_start));
}

static bool build_bucket_index(void) {
    s_bucket_index = dict_alloc(s_dict_count * sizeof(*s_bucket_index));
    if (!s_bucket_index) return false;
    memset(s_bucket_start, 0, sizeof(s_bucket_start));
    for (size_t i = 0; i < s_dict_count; ++i)
        s_bucket_start[(s_dict[i].syllables[0] & 0xFF) + 1]++;
    for (int b = 0; b < INITIAL_BUCKETS; ++b)
        s_bucket_start[b + 1] += s_bucket_start[b];
    size_t fill[INITIAL_BUCKETS];
    memcpy(fill, s_bucket_start, sizeof(fill));
    for (size_t i = 0; i < s_dict_count; ++i) {
        unsigned initial = s_dict[i].syllables[0] & 0xFF;
        if (initial >= INITIAL_BUCKETS) initial = 0;
        s_bucket_index[fill[initial]++] = (uint32_t)i;
    }
    return true;
}

/* 解析一行讀音（空白分隔音節）為音節陣列。 */
static bool parse_reading(const char *reading, syllable_t out[MAX_SYLLABLES], size_t *count) {
    uint8_t codes[ZHUYIN_RAW_MAX];
    size_t len = 0;
    if (!zhuyin_parse_text(reading, codes, sizeof(codes), &len)) return false;
    return parse_syllables(codes, len, out, count);
}

static uint32_t pack_syllable(const syllable_t *s) {
    return (uint32_t)s->initial | ((uint32_t)s->medial << 8) |
           ((uint32_t)s->final << 16) | ((uint32_t)s->tone << 24);
}

static syllable_t unpack_syllable(uint32_t packed) {
    syllable_t s = {(uint8_t)packed, (uint8_t)(packed >> 8),
                    (uint8_t)(packed >> 16), (uint8_t)(packed >> 24), 0};
    return s;
}

/* TSV 格式：讀音<TAB>文字<TAB>分數(可省略)
 * 亦接受 McBopomofo 原始行格式（空白分隔，最後欄為詞；或讀音後接多個單字）。
 * 見 README.md。壞行跳過；全檔無有效詞條視為載入失敗。 */
bool zhuyin_load_dictionary_buffer(char *buffer, size_t size) {
    if (!buffer || size == 0 || size > DICT_MAX_BYTES) {
        free(buffer);
        return false;
    }
    buffer[size] = 0;

    /* 先數行數配置詞條陣列（單字行可展開多詞條，預留 4 倍上限） */
    size_t lines = 1;
    for (size_t i = 0; i < size; ++i) if (buffer[i] == '\n') ++lines;
    /* v3.30: lines*4 reserved ~10 MB for the 56k-line TSV (48 B/entry),
       PSRAM alloc always failed -> lexicon never loaded. TSV is one
       entry per line; small headroom covers single-char expansion. */
    size_t cap = lines + 4096;
    if (cap > DICT_MAX_ENTRIES) cap = DICT_MAX_ENTRIES;
    dict_entry_t *entries = dict_alloc(cap * sizeof(*entries));
    while (!entries && cap > 4096) { cap /= 2; entries = dict_alloc(cap * sizeof(*entries)); }
    if (!entries) { free(buffer); return false; }
    size_t count = 0;

    char *cursor = buffer;
    /* 跳過 UTF-8 BOM */
    if (!strncmp(cursor, "\xef\xbb\xbf", 3)) cursor += 3;
    while (*cursor && count < cap) {
        char *line = cursor;
        char *newline = strchr(line, '\n');
        if (newline) { *newline = 0; cursor = newline + 1; }
        else cursor = line + strlen(line);
        size_t line_len = strlen(line);
        if (line_len && line[line_len - 1] == '\r') line[--line_len] = 0;
        if (!line_len || line[0] == '#') continue;

        char *tab1 = strchr(line, '\t');
        if (tab1) {
            *tab1 = 0;
            char *text = tab1 + 1;
            char *tab2 = strchr(text, '\t');
            int32_t score = 0;
            if (tab2) { *tab2 = 0; score = (int32_t)strtol(tab2 + 1, NULL, 10); }
            syllable_t syllables[MAX_SYLLABLES];
            size_t n = 0;
            size_t text_len = strlen(text);
            if (!text_len || text_len >= ZHUYIN_TEXT_MAX) continue;
            if (!parse_reading(line, syllables, &n)) continue;
            dict_entry_t *entry = &entries[count++];
            memset(entry, 0, sizeof(*entry));
            for (size_t i = 0; i < n; ++i) entry->syllables[i] = pack_syllable(&syllables[i]);
            entry->text = text;
            entry->text_len = (uint8_t)text_len;
            entry->count = (uint8_t)n;
            entry->score = score;
            continue;
        }
        /* 空白分隔：token 陣列（就地切分） */
        char *tokens[16];
        size_t token_count = 0;
        for (char *p = line; *p && token_count < 16;) {
            while (*p == ' ') ++p;
            if (!*p) break;
            tokens[token_count++] = p;
            while (*p && *p != ' ') ++p;
            if (*p) *p++ = 0;
        }
        if (token_count < 2) continue;
        /* 判斷首 token 是否為讀音、次 token 是否為讀音：
         * 詞組行：讀音 讀音… 詞（最後 token 非讀音）
         * 單字行：讀音 字 字…（次 token 非讀音且皆單字） */
        syllable_t probe[MAX_SYLLABLES];
        size_t probe_n = 0;
        bool second_is_reading = parse_reading(tokens[1], probe, &probe_n);
        if (second_is_reading) {
            /* 詞組：最後 token 為詞，其餘拼回讀音（以空白連接已切斷，逐 token 解析） */
            syllable_t syllables[MAX_SYLLABLES];
            size_t n = 0;
            bool ok = true;
            for (size_t t = 0; t + 1 < token_count && ok; ++t) {
                syllable_t part[MAX_SYLLABLES];
                size_t part_n = 0;
                if (!parse_reading(tokens[t], part, &part_n) || n + part_n > MAX_SYLLABLES)
                    ok = false;
                else {
                    memcpy(syllables + n, part, part_n * sizeof(*part));
                    n += part_n;
                }
            }
            char *text = tokens[token_count - 1];
            size_t text_len = strlen(text);
            if (!ok || !n || !text_len || text_len >= ZHUYIN_TEXT_MAX) continue;
            if (count >= cap) break;
            dict_entry_t *entry = &entries[count++];
            memset(entry, 0, sizeof(*entry));
            for (size_t i = 0; i < n; ++i) entry->syllables[i] = pack_syllable(&syllables[i]);
            entry->text = text;
            entry->text_len = (uint8_t)text_len;
            entry->count = (uint8_t)n;
            entry->score = 0;
        } else {
            /* 單字行：首 token 讀音，其餘每 token 為一字（可多字連寫逐字拆） */
            syllable_t syllables[MAX_SYLLABLES];
            size_t n = 0;
            if (!parse_reading(tokens[0], syllables, &n) || n != 1) continue;
            for (size_t t = 1; t < token_count && count < cap; ++t) {
                const char *p = tokens[t];
                while (*p && count < cap) {
                    size_t bytes = 1;
                    while (p[bytes] && ((unsigned char)p[bytes] & 0xc0) == 0x80) ++bytes;
                    dict_entry_t *entry = &entries[count++];
                    memset(entry, 0, sizeof(*entry));
                    entry->syllables[0] = pack_syllable(&syllables[0]);
                    entry->text = p;
                    entry->text_len = (uint8_t)bytes;
                    entry->count = 1;
                    entry->score = 0;
                    p += bytes;
                }
            }
        }
    }
    if (!count) {
        free(entries);
        free(buffer);
        return false;
    }
    zhuyin_release_dictionary();
    s_dict = entries;
    s_dict_count = count;
    s_dict_buffer = buffer;
    /* Index failure only costs speed: queries fall back to a full scan. */
    if (!build_bucket_index()) {
        free(s_bucket_index);
        s_bucket_index = NULL;
        memset(s_bucket_start, 0, sizeof(s_bucket_start));
    }
    return true;
}

/* ---- 候選查詢 / Candidate query ---- */

bool zhuyin_candidates(const uint8_t *codes, size_t len, size_t skip, zhuyin_result_t *out) {
    if (!out || !codes || len > ZHUYIN_RAW_MAX) return false;
    memset(out, 0, sizeof(*out));
    if (!len) return true;
    syllable_t query[MAX_SYLLABLES];
    size_t query_count = 0;
    if (!parse_syllables(codes, len, query, &query_count)) return false;

    /* Retained across queries: allocating 48 KiB per keystroke would churn
     * the PSRAM heap for no benefit. Single UI task only. */
    static match_t *storage;
    if (!storage) storage = dict_alloc(MAX_MATCHES * sizeof(*storage));
    if (!storage) return false;
    matches_t matches = {.items = storage, .count = 0, .cap = MAX_MATCHES, .total = 0};

    /* SD 詞庫（分數由轉換器正規化；整體加權高於內建表同級詞條）。
     * 只掃首音節聲母相同的 bucket；無索引時全掃。 */
    size_t scan_begin = 0, scan_end = s_dict_count;
    if (s_bucket_index) {
        unsigned initial = query[0].initial;
        if (initial >= INITIAL_BUCKETS) initial = 0;
        scan_begin = s_bucket_start[initial];
        scan_end = s_bucket_start[initial + 1];
    }
    for (size_t scan = scan_begin; scan < scan_end; ++scan) {
        const dict_entry_t *entry =
            &s_dict[s_bucket_index ? s_bucket_index[scan] : scan];
        syllable_t syllables[MAX_SYLLABLES];
        for (size_t s = 0; s < entry->count; ++s)
            syllables[s] = unpack_syllable(entry->syllables[s]);
        consider_entry(&matches, query, query_count, syllables, entry->count,
                       entry->text, entry->text_len, 100000 + entry->score);
    }
    /* 內建詞組 / built-in phrases */
    size_t phrase_count = sizeof(zhuyin_builtin_phrases) / sizeof(zhuyin_builtin_phrases[0]);
    for (size_t i = 0; i < phrase_count; ++i) {
        syllable_t syllables[MAX_SYLLABLES];
        size_t n = 0;
        if (!parse_reading(zhuyin_builtin_phrases[i].reading, syllables, &n)) continue;
        consider_entry(&matches, query, query_count, syllables, n,
                       zhuyin_builtin_phrases[i].text,
                       strlen(zhuyin_builtin_phrases[i].text),
                       90000 - (int32_t)i * 10);
    }
    /* 內建單字 / built-in single characters */
    size_t single_count = sizeof(zhuyin_builtin_singles) / sizeof(zhuyin_builtin_singles[0]);
    for (size_t i = 0; i < single_count; ++i) {
        syllable_t syllables[MAX_SYLLABLES];
        size_t n = 0;
        if (!parse_reading(zhuyin_builtin_singles[i].reading, syllables, &n) || n != 1)
            continue;
        const char *p = zhuyin_builtin_singles[i].chars;
        int32_t rank = 0;
        while (*p) {
            size_t bytes = 1;
            while (p[bytes] && ((unsigned char)p[bytes] & 0xc0) == 0x80) ++bytes;
            consider_entry(&matches, query, query_count, syllables, 1, p, bytes,
                           80000 - (int32_t)i * 10 - rank);
            p += bytes;
            ++rank;
        }
    }

    qsort(matches.items, matches.count, sizeof(*matches.items), match_compare);

    /* 去重（同文字+同消耗）後分頁 / dedupe then page.
     * McBopomofo also lists the Bopomofo symbols themselves as entries;
     * they are never useful candidates, so skip symbol-only texts. */
    size_t seen = 0;
    for (size_t i = 0; i < matches.count; ++i) {
        const match_t *match = &matches.items[i];
        bool duplicate = false;
        for (size_t j = 0; j < i; ++j) {
            const match_t *prev = &matches.items[j];
            if (prev->consume_syllables == match->consume_syllables &&
                prev->text_len == match->text_len &&
                !memcmp(prev->text, match->text, match->text_len)) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        {
            bool symbol_only = match->text_len > 0;
            for (size_t b = 0; b + 2 < match->text_len + 1 && b < match->text_len;) {
                const unsigned char *u = (const unsigned char *)match->text + b;
                if (u[0] == 0xE3 && b + 2 < match->text_len) {
                    uint32_t cp = ((uint32_t)(u[0] & 0x0F) << 12) |
                                  ((uint32_t)(u[1] & 0x3F) << 6) | (u[2] & 0x3F);
                    if (cp < 0x3105 || cp > 0x312F) { symbol_only = false; break; }
                    b += 3;
                } else { symbol_only = false; break; }
            }
            if (symbol_only) continue;
        }
        if (seen++ < skip) continue;
        if (out->count == ZHUYIN_CANDIDATES) { out->has_more = true; break; }
        zhuyin_candidate_t *item = &out->items[out->count++];
        memcpy(item->text, match->text, match->text_len);
        item->text[match->text_len] = 0;
        item->consume = query[match->consume_syllables - 1].end;
        zhuyin_format(codes, item->consume, item->reading, sizeof(item->reading));
    }
    if (!out->has_more && matches.total > matches.count) out->has_more = true;
    return true;
}
