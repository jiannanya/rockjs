#include "runtime/date_text.hpp"
#include <array>
#include <charconv>
#include <cmath>
#include <ctime>
#include <limits>
#include <optional>
namespace rockjs {
namespace {
using date_text::months;
constexpr std::array days{"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
// Normalizing the fields arithmetically also handles months and days outside their ranges.
int64_t civilSeconds(int64_t y, int64_t month, int64_t day, int64_t hour, int64_t minute,
                     int64_t second) {
    int64_t years = (month >= 0 ? month : month - 11) / 12;
    y += years;
    int64_t m = month - years * 12 + 1;
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400, year = y - era * 400;
    int64_t days = era * 146097 + year * 365 + year / 4 - year / 100 +
                   (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + day - 1 - 719468;
    return ((days * 24 + hour) * 60 + minute) * 60 + second;
}
int64_t civilSeconds(const std::tm &t) {
    return civilSeconds(int64_t(t.tm_year) + 1900, t.tm_mon, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
}
struct DateText {
    char *next;
    void add(std::string_view s) {
        for (char c : s)
            *next++ = c;
    }
    void digits(unsigned n, unsigned width) {
        char buf[16];
        auto end = std::to_chars(buf, buf + sizeof buf, n).ptr;
        for (unsigned i = unsigned(end - buf); i < width; ++i)
            *next++ = '0';
        for (auto p = buf; p != end; ++p)
            *next++ = *p;
    }
    void two(int n) {
        *next++ = char('0' + n / 10);
        *next++ = char('0' + n % 10);
    }
    void year(int y, bool iso = false) {
        bool extended = iso && (y < 0 || y > 9999);
        if (y < 0 || extended)
            *next++ = y < 0 ? '-' : '+';
        digits(unsigned(std::abs(y)), extended ? 6 : 4);
    }
    void time(int h, int m, int s) {
        two(h);
        add(":");
        two(m);
        add(":");
        two(s);
    }
};
std::tm utcCalendar(int64_t seconds) {
    int64_t days = seconds / 86400;
    int time = int(seconds % 86400);
    if (time < 0) {
        --days;
        time += 86400;
    }
    // Invert civilSeconds using the same March-based 400-year Gregorian cycle.
    const int64_t civil = days + 719468;
    const int64_t era = (civil >= 0 ? civil : civil - 146096) / 146097;
    const int inEra = int(civil - era * 146097);
    const int yearInEra = (inEra - inEra / 1460 + inEra / 36524 - inEra / 146096) / 365;
    const int dayInYear = inEra - (365 * yearInEra + yearInEra / 4 - yearInEra / 100);
    const int marchMonth = (5 * dayInYear + 2) / 153;
    const int month = marchMonth + (marchMonth < 10 ? 3 : -9);
    const int year = int(era * 400 + yearInEra) + int(month <= 2);
    const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);

    std::tm result{};
    result.tm_year = year - 1900;
    result.tm_mon = month - 1;
    result.tm_mday = dayInYear - (153 * marchMonth + 2) / 5 + 1;
    result.tm_yday = month <= 2 ? dayInYear - 306 : dayInYear + 59 + leap;
    result.tm_wday = int((days + 4) % 7);
    if (result.tm_wday < 0)
        result.tm_wday += 7;
    result.tm_hour = time / 3600;
    result.tm_min = (time / 60) % 60;
    result.tm_sec = time % 60;
    return result;
}
std::tm hostCalendar(int64_t seconds) {
    std::tm tm{};
    if (double(seconds) < double(std::numeric_limits<std::time_t>::lowest()) ||
        double(seconds) > double(std::numeric_limits<std::time_t>::max()))
        return tm;
    const auto sec = std::time_t(seconds);
#ifdef _WIN32
    localtime_s(&tm, &sec);
#else
    localtime_r(&sec, &tm);
#endif
    return tm;
}

int64_t offsetAt(int64_t seconds) {
    const auto local = hostCalendar(seconds);
#if defined(__APPLE__) || defined(__FreeBSD__) || (defined(__GLIBC__) && defined(__USE_MISC))
    if (local.tm_mday)
        return local.tm_gmtoff;
#endif
    return civilSeconds(local) - seconds;
}

// The reference engine truncates twice. Sub-second timestamps before
// 1970 select the next whole second. Historical offsets lose any seconds
// within a minute, independently of the sign of the offset.
int64_t minuteOffset(double milliseconds) {
    return offsetAt(int64_t(milliseconds / 1000)) / 60;
}
} // namespace

std::tm calendar(double ms, bool utc, LocalTimePolicy policy) {
    const auto seconds = int64_t(std::floor(ms / 1000));
    if (utc)
        return utcCalendar(seconds);
    if (policy == LocalTimePolicy::QuickJS)
        return utcCalendar(seconds + minuteOffset(ms) * 60);
    return hostCalendar(seconds);
}
double clipDate(double ms) {
    return std::abs(ms) <= 8.64e15 ? std::trunc(ms) + 0.0 : NAN;
}
DateFields dateFields(double ms, bool utc, LocalTimePolicy policy) {
    double seconds = std::floor(ms / 1000);
    auto t = calendar(ms, utc, policy);
    return {double(t.tm_year + 1900), double(t.tm_mon), double(t.tm_mday),  double(t.tm_hour),
            double(t.tm_min),         double(t.tm_sec), ms - 1000 * seconds};
}
double timezoneOffset(double ms, LocalTimePolicy policy) {
    if (!std::isfinite(ms))
        return NAN;
    if (policy == LocalTimePolicy::QuickJS)
        return double(-minuteOffset(ms));
    return double(-offsetAt(int64_t(std::floor(ms / 1000)))) / 60;
}
namespace {
double resolveLocalTime(int64_t wall, double milliseconds, LocalTimePolicy policy) {
    if (std::abs(double(wall)) > 8.65e12)
        return NAN;
    // QuickJS samples the offset once, using the local components as a
    // UTC timestamp, even inside a daylight-saving transition.
    if (policy == LocalTimePolicy::QuickJS) {
        const auto wallTime = double(wall) * 1000 + milliseconds;
        return wallTime - double(minuteOffset(wallTime)) * 60000;
    }
    // Offsets are less than 24 hours. In an overlap prefer the earlier
    // instant. In a gap advance the wall time by the change in offset.
    auto before = offsetAt(wall - 172800);
    auto earlier = wall - before;
    auto offset = offsetAt(earlier);
    if (offset != before) {
        auto alternative = wall - offset;
        if (offsetAt(alternative) == offset)
            earlier = alternative;
    }
    return double(earlier) * 1000 + milliseconds;
}

double zonedInstant(int64_t wall, int ms, int offset, LocalTimePolicy policy) {
    // In QuickJS mode Date.parse checks the civil time before applying the
    // explicit zone. The Date constructor separately clips the final timestamp.
    const double stamp = double(wall) * 1000 + ms;
    if (policy == LocalTimePolicy::QuickJS)
        return clipDate(stamp) - double(offset) * 60000;
    return clipDate(stamp - double(offset) * 60000);
}
} // namespace

double date_text::instant(int year, int month, int day, int hour, int minute, int second, int ms,
                          int offset, bool local, LocalTimePolicy policy) {
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || hour > 24 ||
        minute < 0 || minute > 59 || second < 0 || second > 59 || ms < 0 ||
        (hour == 24 && (minute || second || ms)))
        return NAN;
    const auto wall = civilSeconds(year, month - 1, day, hour, minute, second);
    return local ? clipDate(resolveLocalTime(wall, ms, policy)) : zonedInstant(wall, ms, offset, policy);
}

double makeDate(const DateFields &p, bool utc, LocalTimePolicy policy) {
    for (double part : p)
        if (!std::isfinite(part))
            return NAN;
    double y = p[0] + std::floor(p[1] / 12);
    int month = int(std::fmod(p[1], 12));
    if (month < 0)
        month += 12;
    // A Gregorian 400-year cycle contains exactly 146097 days.
    double cycles = std::floor(y / 400);
    if (!std::isfinite(y))
        return NAN;
    int year = int(std::fmod(y, 400));
    if (year < 0)
        year += 400;
    double days = cycles * 146097 + double(civilSeconds(year, month, 1, 0, 0, 0) / 86400) + p[2] - 1;
    double clock = p[3] * 3600000 + p[4] * 60000 + p[5] * 1000 + p[6];
    double ms = days * 86400000 + clock;
    if (utc || !(std::abs(ms) <= 8.64e15 + 86400000))
        return clipDate(ms);
    double sec = std::floor(ms / 1000);
    return clipDate(resolveLocalTime(int64_t(sec), ms - sec * 1000, policy));
}
namespace {
struct PrintedLocalDate {
    int64_t wall;
    bool validFields;
    int offset;

    PrintedLocalDate(const std::tm &fields, int64_t utc)
        : wall(civilSeconds(fields)), validFields(fields.tm_mday > 0 && fields.tm_sec < 60),
          offset(validFields ? int((wall - utc) / 60) : 0) {}

    std::optional<double> parsed(LocalTimePolicy policy) const {
        if (validFields && std::abs(offset) < 1440)
            return zonedInstant(wall, 0, offset, policy);
        return {};
    }
};
} // namespace
std::optional<double> parseLocalDateRoundTrip(double ms, LocalTimePolicy policy) {
    if (!std::isfinite(ms))
        return NAN;
    const auto sec = int64_t(std::floor(ms / 1000));
    return PrintedLocalDate(calendar(ms, false, policy), sec).parsed(policy);
}
std::string_view formatDate(double ms, DateFormat format, DateTextBuffer &buffer, double *parsed,
                            LocalTimePolicy policy) {
    const bool iso = format == DateFormat::ISO, utc = format == DateFormat::UTC;
    if (parsed)
        *parsed = NAN;
    if (!std::isfinite(ms))
        return "Invalid Date";
    auto sec = int64_t(std::floor(ms / 1000));
    auto t = calendar(ms, utc || iso, policy);
    DateText out{buffer.data()};
    int y = t.tm_year + 1900;
    bool locale = format == DateFormat::Locale || format == DateFormat::LocaleDay ||
                  format == DateFormat::LocaleTime;
    if (iso) {
        out.year(y, true);
        out.add("-");
        out.two(t.tm_mon + 1);
        out.add("-");
        out.two(t.tm_mday);
        out.add("T");
    } else if (locale) {
        if (format != DateFormat::LocaleTime) {
            out.two(t.tm_mon + 1);
            out.add("/");
            out.two(t.tm_mday);
            out.add("/");
            out.year(y);
        }
        if (format == DateFormat::Locale)
            out.add(", ");
        if (format != DateFormat::LocaleDay) {
            out.time(t.tm_hour % 12 ? t.tm_hour % 12 : 12, t.tm_min, t.tm_sec);
            out.add(t.tm_hour < 12 ? " AM" : " PM");
        }
        return {buffer.data(), out.next};
    } else {
        if (format != DateFormat::Time) {
            out.add(days[t.tm_wday]);
            out.add(utc ? ", " : " ");
            if (!utc) {
                out.add(months[t.tm_mon]);
                out.add(" ");
            }
            out.two(t.tm_mday);
            out.add(" ");
            if (utc) {
                out.add(months[t.tm_mon]);
                out.add(" ");
            }
            out.year(y);
            if (format == DateFormat::Day)
                return {buffer.data(), out.next};
            out.add(" ");
        }
    }
    out.time(t.tm_hour, t.tm_min, t.tm_sec);
    if (iso) {
        const auto fraction = unsigned(ms - double(sec) * 1000);
        out.add(".");
        out.two(fraction / 10);
        *out.next++ = char('0' + fraction % 10);
        out.add("Z");
        if (parsed)
            *parsed = ms;
    } else {
        out.add(" GMT");
        if (utc) {
            if (parsed)
                *parsed = double(sec) * 1000;
        } else {
            const PrintedLocalDate local(t, sec);
            const int offset = local.offset;
            out.add(offset < 0 ? "-" : "+");
            out.two(std::abs(offset) / 60);
            out.two(std::abs(offset) % 60);
            if (parsed && format == DateFormat::Local)
                *parsed = local.parsed(policy).value_or(NAN);
        }
    }
    return {buffer.data(), out.next};
}
} // namespace rockjs
