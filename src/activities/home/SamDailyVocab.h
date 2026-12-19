#pragma once

#include <cstdint>

// SamOS v2.7 home daily-word card: pure date/index arithmetic, split out
// of InxRecentActivity so the host test can compile it directly. The card
// walks /samos/vocab.tsv in file order, one word per calendar day; the
// persisted anchor (day number + index, /samos/vocab_daily.txt) lives in
// the activity. Manual 上一個/下一個 browsing re-anchors to the browsed
// word, so the next day continues from wherever the user left off.
namespace samDailyVocab {

// Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant's
// days_from_civil). Local calendar date in, so the word rolls over at
// local midnight regardless of timezone.
constexpr int64_t daysFromCivil(int year, unsigned month, unsigned day) {
  year -= month <= 2;
  const int era = (year >= 0 ? year : year - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(year - era * 400);
  const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

// Index `elapsedDays` steps from `index` in a list of `count`, wrapping
// both ways. Negative elapsed (clock moved backwards) never rewinds the
// daily word: the caller clamps elapsed to >= 0 for day rollover, and
// only manual browsing passes -1. -1 when the list is empty.
constexpr int advanceIndex(int index, int count, int64_t elapsedDays) {
  if (count <= 0) return -1;
  int64_t next = (static_cast<int64_t>(index) + elapsedDays) % count;
  if (next < 0) next += count;
  return static_cast<int>(next);
}

}  // namespace samDailyVocab
