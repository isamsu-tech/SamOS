#pragma once
// SamOS lunar date label for the home clock. The conversion itself is the
// upstream ChineseAlmanac table lookup (1900-2100, leap months included);
// this wrapper only formats it with Traditional Chinese month/day names
// (臘月, 閏六月, 冬月廿六) instead of the almanac face's Simplified names.
#include <cstddef>
#include <ctime>

namespace sam {

// Writes e.g. "冬月初七" or "閏六月初一" into out. Returns false (out set to
// "") when the date is outside the almanac table range.
bool formatLunarDate(const std::tm& local, char* out, size_t outSize);

}  // namespace sam
