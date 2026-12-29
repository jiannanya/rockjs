#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string_view>
namespace rockjs {
inline double currentTimeMilliseconds() {
    return double(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count());
}
// Year, zero-based month, day of month, hour, minute, second, millisecond.
using DateFields = std::array<double, 7>;
enum class LocalTimePolicy { Standard, QuickJS };
DateFields dateFields(double ms, bool utc, LocalTimePolicy);
double makeDate(const DateFields &, bool utc, LocalTimePolicy);
double clipDate(double ms);
double timezoneOffset(double ms, LocalTimePolicy);
std::tm calendar(double milliseconds, bool utc, LocalTimePolicy);
double parseDate(std::string_view source, LocalTimePolicy);
std::optional<double> parseLocalDateRoundTrip(double milliseconds, LocalTimePolicy);
enum class DateFormat { Local, Day, Time, UTC, ISO, Locale, LocaleDay, LocaleTime };
// The longest form has a six-digit year and a numeric timezone.
using DateTextBuffer = std::array<char, 64>;
std::string_view formatDate(double milliseconds, DateFormat, DateTextBuffer &, double *parsed = nullptr,
                            LocalTimePolicy = LocalTimePolicy::Standard);
} // namespace rockjs
