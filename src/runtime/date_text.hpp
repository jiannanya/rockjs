#pragma once
#include "runtime/calendar.hpp"

namespace rockjs::date_text {
inline constexpr std::array months{"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                   "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

// Month and day are one-based. An explicit offset is in minutes east of UTC.
double instant(int year, int month, int day, int hour, int minute, int second, int ms,
               int offset, bool local, LocalTimePolicy);
} // namespace rockjs::date_text
