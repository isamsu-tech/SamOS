/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 * 中文：簡繁轉換引擎實作。詞組最長匹配優先，單字對照保底；
 * SD 表為 OpenCC 文字字典格式，載入後排序供二分查找。
 * English: Conversion engine. Longest phrase match first, character
 * mapping as fallback; SD tables use the OpenCC text dictionary format
 * and are sorted after loading for binary search.
 */
#include "ZhConvert.h"
#include "zh_convert_tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#define ZH_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define ZH_REALLOC(p, n) \
    heap_caps_realloc((p), (n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#else
#define ZH_ALLOC(n) malloc(n)
#define ZH_REALLOC(p, n) realloc((p), (n))
#endif

#define ZH_SD_FILE_MAX (8u * 1024u * 1024u)
#define ZH_SD_ENTRIES_MAX 262144u

typedef struct {
    const char *from, *to;
    uint32_t first_cp;
    uint16_t from_len, to_len; /* bytes */
    uint16_t from_cps;
} phrase_entry_t;

typedef struct {
    const zh_char_pair_t *chars;
    size_t char_count;
    const phrase_entry_t *phrases;
    size_t phrase_count;
    /* owned SD storage, NULL for built-in tables */
    void *owned_chars, *owned_phrases, *owned_blob;
    bool chars_sd, phrases_sd;
} direction_t;

static direction_t s_s2t, s_t2s;
static bool s_builtin_ready;
static phrase_entry_t *s_builtin_s2t_phrases, *s_builtin_t2s_phrases;

/* ---- UTF-8 helpers (self-contained; no book-layer dependency) ---- */
static size_t utf8_decode(const unsigned char *s, size_t n, uint32_t *cp) {
    *cp = 0xfffd;
    if (!n) return 0;
    if (s[0] < 0x80) { *cp = s[0]; return 1; }
    size_t k = s[0] >= 0xc2 && s[0] <= 0xdf ? 2 :
               s[0] >= 0xe0 && s[0] <= 0xef ? 3 :
               s[0] >= 0xf0 && s[0] <= 0xf4 ? 4 : 0;
    if (!k || k > n) return 1;
    uint32_t c = s[0] & (0x7f >> k);
    for (size_t j = 1; j < k; ++j) {
        if ((s[j] & 0xc0) != 0x80) return 1;
        c = (c << 6) | (s[j] & 63);
    }
    if ((k == 2 && c < 0x80) || (k == 3 && c < 0x800) ||
        (k == 4 && c < 0x10000) || (c >= 0xd800 && c <= 0xdfff) ||
        c > 0x10ffff) return 1;
    *cp = c;
    return k;
}

static size_t utf8_encode(uint32_t cp, char out[4]) {
    if (!cp || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) cp = 0xfffd;
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (char)(0xc0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 63));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xe0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 63));
        out[2] = (char)(0x80 | (cp & 63));
        return 3;
    }
    out[0] = (char)(0xf0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 63));
    out[2] = (char)(0x80 | ((cp >> 6) & 63));
    out[3] = (char)(0x80 | (cp & 63));
    return 4;
}

static size_t utf8_count(const char *s, size_t n, uint32_t *first_cp) {
    size_t count = 0;
    *first_cp = 0;
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        size_t k = utf8_decode((const unsigned char *)s + i, n - i, &cp);
        if (!count) *first_cp = cp;
        ++count;
        i += k ? k : 1;
    }
    return count;
}

/* ---- built-in index ---- */
static phrase_entry_t *build_phrase_index(const zh_phrase_t *table,
                                          size_t count) {
    phrase_entry_t *index = ZH_ALLOC(count * sizeof(*index));
    if (!index) return NULL;
    for (size_t i = 0; i < count; ++i) {
        uint32_t first = 0;
        size_t from_len = strlen(table[i].from);
        size_t cps = utf8_count(table[i].from, from_len, &first);
        index[i] = (phrase_entry_t){table[i].from, table[i].to, first,
                                    (uint16_t)from_len,
                                    (uint16_t)strlen(table[i].to),
                                    (uint16_t)cps};
    }
    return index;
}

static void ensure_builtin(void) {
    if (s_builtin_ready) return;
    s_builtin_ready = true;
    s_s2t.chars = s_zh_s2t_chars;
    s_s2t.char_count = sizeof(s_zh_s2t_chars) / sizeof(s_zh_s2t_chars[0]);
    s_t2s.chars = s_zh_t2s_chars;
    s_t2s.char_count = sizeof(s_zh_t2s_chars) / sizeof(s_zh_t2s_chars[0]);
    /* Phrase index allocation may fail under memory pressure; character
     * conversion still works and phrases retry on the next call. */
    phrase_entry_t *s2t = build_phrase_index(
        s_zh_s2t_phrases, sizeof(s_zh_s2t_phrases) / sizeof(s_zh_s2t_phrases[0]));
    phrase_entry_t *t2s = build_phrase_index(
        s_zh_t2s_phrases, sizeof(s_zh_t2s_phrases) / sizeof(s_zh_t2s_phrases[0]));
    if (s2t && !s_builtin_s2t_phrases) s_builtin_s2t_phrases = s2t;
    else if (s2t) free(s2t);
    if (t2s && !s_builtin_t2s_phrases) s_builtin_t2s_phrases = t2s;
    else if (t2s) free(t2s);
    if (!s_s2t.phrases_sd) {
        s_s2t.phrases = s_builtin_s2t_phrases;
        s_s2t.phrase_count = s_builtin_s2t_phrases
            ? sizeof(s_zh_s2t_phrases) / sizeof(s_zh_s2t_phrases[0]) : 0;
    }
    if (!s_t2s.phrases_sd) {
        s_t2s.phrases = s_builtin_t2s_phrases;
        s_t2s.phrase_count = s_builtin_t2s_phrases
            ? sizeof(s_zh_t2s_phrases) / sizeof(s_zh_t2s_phrases[0]) : 0;
    }
    if (!s2t || !t2s) s_builtin_ready = false;
}

/* ---- lookup ---- */
static uint32_t char_lookup(const direction_t *d, uint32_t cp) {
    if (cp > 0xffff || !d->char_count) return 0;
    size_t lo = 0, hi = d->char_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cp < d->chars[mid].from) hi = mid;
        else if (cp > d->chars[mid].from) lo = mid + 1;
        else return d->chars[mid].to;
    }
    return 0;
}

/* Longest phrase starting at s[0..n). When equal_length_only is set,
 * phrases whose replacement has a different byte length are skipped
 * (shorter phrases may still match). Returns NULL when none match. */
static const phrase_entry_t *phrase_lookup(const direction_t *d,
                                           const char *s, size_t n,
                                           uint32_t first_cp,
                                           bool equal_length_only) {
    size_t lo = 0, hi = d->phrase_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (d->phrases[mid].first_cp < first_cp) lo = mid + 1;
        else hi = mid;
    }
    for (size_t i = lo; i < d->phrase_count &&
                        d->phrases[i].first_cp == first_cp; ++i) {
        const phrase_entry_t *p = &d->phrases[i];
        if (p->from_len > n) continue;
        if (equal_length_only && p->from_len != p->to_len) continue;
        if (!memcmp(s, p->from, p->from_len)) return p;
    }
    return NULL;
}

static const direction_t *direction(zh_convert_mode_t mode) {
    ensure_builtin();
    return mode == ZH_CONVERT_TO_TRADITIONAL ? &s_s2t :
           mode == ZH_CONVERT_TO_SIMPLIFIED ? &s_t2s : NULL;
}

size_t zh_convert_utf8_inplace(char *utf8, size_t len,
                               zh_convert_mode_t mode) {
    const direction_t *d = direction(mode);
    if (!d || !utf8) return 0;
    size_t changed = 0;
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        size_t k = utf8_decode((const unsigned char *)utf8 + i, len - i, &cp);
        if (cp < 0x2e80) { i += k ? k : 1; continue; } /* ASCII/punct fast path */
        const phrase_entry_t *p =
            phrase_lookup(d, utf8 + i, len - i, cp, true);
        if (p) {
            if (memcmp(utf8 + i, p->to, p->to_len)) {
                memcpy(utf8 + i, p->to, p->to_len);
                ++changed;
            }
            i += p->from_len;
            continue;
        }
        uint32_t to = char_lookup(d, cp);
        if (to && to != cp) {
            char encoded[4];
            if (utf8_encode(to, encoded) == k) {
                memcpy(utf8 + i, encoded, k);
                ++changed;
            }
        }
        i += k ? k : 1;
    }
    return changed;
}

char *zh_convert_utf8_dup(const char *utf8, size_t len,
                          zh_convert_mode_t mode, size_t *out_len) {
    const direction_t *d = direction(mode);
    if (!utf8) return NULL;
    size_t cap = len + 64, used = 0;
    char *out = ZH_ALLOC(cap);
    if (!out) return NULL;
    for (size_t i = 0; i < len;) {
        const char *piece;
        char encoded[4];
        size_t piece_len, advance;
        uint32_t cp;
        size_t k = utf8_decode((const unsigned char *)utf8 + i, len - i, &cp);
        const phrase_entry_t *p =
            d && cp >= 0x2e80
                ? phrase_lookup(d, utf8 + i, len - i, cp, false)
                : NULL;
        if (p) {
            piece = p->to;
            piece_len = p->to_len;
            advance = p->from_len;
        } else {
            uint32_t to = d ? char_lookup(d, cp) : 0;
            if (to && to != cp) {
                piece_len = utf8_encode(to, encoded);
                piece = encoded;
            } else {
                piece = utf8 + i;
                piece_len = k ? k : 1;
            }
            advance = k ? k : 1;
        }
        if (used + piece_len + 1 > cap) {
            size_t next = cap * 2;
            while (used + piece_len + 1 > next) next *= 2;
            char *grown = ZH_REALLOC(out, next);
            if (!grown) { free(out); return NULL; }
            out = grown;
            cap = next;
        }
        memcpy(out + used, piece, piece_len);
        used += piece_len;
        i += advance;
    }
    out[used] = 0;
    if (out_len) *out_len = used;
    return out;
}

/* ---- SD tables (OpenCC text dictionary format) ---- */
static int cmp_char_pair(const void *a, const void *b) {
    uint16_t x = ((const zh_char_pair_t *)a)->from;
    uint16_t y = ((const zh_char_pair_t *)b)->from;
    return x < y ? -1 : x > y;
}

static int cmp_phrase(const void *a, const void *b) {
    const phrase_entry_t *x = a, *y = b;
    if (x->first_cp != y->first_cp)
        return x->first_cp < y->first_cp ? -1 : 1;
    if (x->from_cps != y->from_cps)
        return x->from_cps > y->from_cps ? -1 : 1; /* longest first */
    return strcmp(x->from, y->from);
}

/* Parse one dictionary file in place inside blob (tabs/newlines become
 * NULs). want_phrases=false keeps 1->1 character pairs only;
 * want_phrases=true keeps phrases of >=2 codepoints. First value wins
 * when a line lists several. Returns entry count, 0 on failure. */
static size_t parse_dictionary(char *blob, size_t len, bool want_phrases,
                               zh_char_pair_t **chars_out,
                               phrase_entry_t **phrases_out) {
    size_t cap = 1024, count = 0;
    void *entries = ZH_ALLOC(cap * (want_phrases ? sizeof(phrase_entry_t)
                                                 : sizeof(zh_char_pair_t)));
    if (!entries) return 0;
    size_t i = 0;
    /* skip UTF-8 BOM */
    if (len >= 3 && !memcmp(blob, "\xef\xbb\xbf", 3)) i = 3;
    while (i < len) {
        size_t line_start = i;
        while (i < len && blob[i] != '\n') ++i;
        size_t line_end = i;
        if (i < len) blob[i++] = 0;
        while (line_end > line_start &&
               (blob[line_end - 1] == '\r' || blob[line_end - 1] == ' ' ||
                blob[line_end - 1] == '\t'))
            blob[--line_end] = 0;
        char *line = blob + line_start;
        if (!*line || *line == '#') continue;
        char *tab = strchr(line, '\t');
        if (!tab || tab == line) continue;
        *tab = 0;
        char *value = tab + 1;
        while (*value == ' ' || *value == '\t') ++value;
        char *space = strpbrk(value, " \t");
        if (space) *space = 0;
        if (!*value) continue;
        uint32_t from_first, to_first;
        size_t from_cps = utf8_count(line, strlen(line), &from_first);
        size_t to_cps = utf8_count(value, strlen(value), &to_first);
        if (want_phrases ? from_cps < 2
                         : (from_cps != 1 || to_cps != 1 ||
                            from_first > 0xffff || to_first > 0xffff))
            continue;
        if (count == cap) {
            if (cap >= ZH_SD_ENTRIES_MAX) break;
            cap *= 2;
            void *grown = ZH_REALLOC(
                entries, cap * (want_phrases ? sizeof(phrase_entry_t)
                                             : sizeof(zh_char_pair_t)));
            if (!grown) { free(entries); return 0; }
            entries = grown;
        }
        if (want_phrases) {
            ((phrase_entry_t *)entries)[count++] = (phrase_entry_t){
                line, value, from_first, (uint16_t)strlen(line),
                (uint16_t)strlen(value), (uint16_t)from_cps};
        } else {
            ((zh_char_pair_t *)entries)[count++] =
                (zh_char_pair_t){(uint16_t)from_first, (uint16_t)to_first};
        }
    }
    if (!count) { free(entries); return 0; }
    if (want_phrases) {
        qsort(entries, count, sizeof(phrase_entry_t), cmp_phrase);
        *phrases_out = entries;
    } else {
        qsort(entries, count, sizeof(zh_char_pair_t), cmp_char_pair);
        *chars_out = entries;
    }
    return count;
}

static zh_convert_mode_t s_mode = ZH_CONVERT_OFF;
void zh_convert_set_mode(zh_convert_mode_t mode) {
    s_mode = mode <= ZH_CONVERT_TO_SIMPLIFIED ? mode : ZH_CONVERT_OFF;
}
zh_convert_mode_t zh_convert_get_mode(void) { return s_mode; }

bool zh_convert_load_table(zh_convert_table_t table, char *blob, size_t len) {
    ensure_builtin();
    if (!blob || !len || len > ZH_SD_FILE_MAX) { free(blob); return false; }
    blob[len] = 0;
    direction_t *d = (table == ZH_TABLE_S2T_CHARS || table == ZH_TABLE_S2T_PHRASES)
                         ? &s_s2t : &s_t2s;
    bool want_phrases = table == ZH_TABLE_S2T_PHRASES ||
                        table == ZH_TABLE_T2S_PHRASES;
    zh_char_pair_t *chars = NULL;
    phrase_entry_t *phrases = NULL;
    size_t count = parse_dictionary(blob, len, want_phrases, &chars, &phrases);
    if (!count) { free(blob); return false; }
    if (want_phrases) {
        if (d->phrases_sd) { free(d->owned_phrases); free(d->owned_blob); }
        /* blob ownership is shared with the phrase strings; character
         * tables copy codepoints out and free their blob immediately. */
        d->phrases = phrases;
        d->phrase_count = count;
        d->owned_phrases = phrases;
        d->owned_blob = blob;
        d->phrases_sd = true;
    } else {
        if (d->chars_sd) free(d->owned_chars);
        d->chars = chars;
        d->char_count = count;
        d->owned_chars = chars;
        d->chars_sd = true;
        free(blob);
    }
    return true;
}

void zh_convert_unload_sd(void) {
    direction_t *dirs[2] = {&s_s2t, &s_t2s};
    for (int i = 0; i < 2; ++i) {
        direction_t *d = dirs[i];
        if (d->chars_sd) {
            free(d->owned_chars);
            d->owned_chars = NULL;
            d->chars_sd = false;
        }
        if (d->phrases_sd) {
            free(d->owned_phrases);
            free(d->owned_blob);
            d->owned_phrases = d->owned_blob = NULL;
            d->phrases_sd = false;
        }
    }
    /* restore built-in tables (indexes are kept, never freed) */
    s_s2t.chars = s_zh_s2t_chars;
    s_s2t.char_count = sizeof(s_zh_s2t_chars) / sizeof(s_zh_s2t_chars[0]);
    s_t2s.chars = s_zh_t2s_chars;
    s_t2s.char_count = sizeof(s_zh_t2s_chars) / sizeof(s_zh_t2s_chars[0]);
    s_s2t.phrases = s_builtin_s2t_phrases;
    s_s2t.phrase_count = s_builtin_s2t_phrases
        ? sizeof(s_zh_s2t_phrases) / sizeof(s_zh_s2t_phrases[0]) : 0;
    s_t2s.phrases = s_builtin_t2s_phrases;
    s_t2s.phrase_count = s_builtin_t2s_phrases
        ? sizeof(s_zh_t2s_phrases) / sizeof(s_zh_t2s_phrases[0]) : 0;
}

void zh_convert_info(zh_convert_info_t *info) {
    ensure_builtin();
    if (!info) return;
    *info = (zh_convert_info_t){
        s_s2t.char_count, s_s2t.phrase_count,
        s_t2s.char_count, s_t2s.phrase_count,
        s_s2t.chars_sd, s_s2t.phrases_sd,
        s_t2s.chars_sd, s_t2s.phrases_sd};
}
