#include "runtime/date_text.hpp"
#include <array>
#include <charconv>
#include <cmath>
#include <optional>
#include <utility>

namespace rockjs {
namespace {
using date_text::instant;
using date_text::months;

struct Reader {
    std::string_view s;
    bool take(char c) {
        if (s.empty() || s.front() != c)
            return false;
        s.remove_prefix(1);
        return true;
    }
    bool take(std::string_view prefix) {
        if (!s.starts_with(prefix))
            return false;
        s.remove_prefix(prefix.size());
        return true;
    }
    int digits(int n) {
        if (int(s.size()) < n)
            return -1;
        int value = 0;
        for (int i = 0; i < n; i++) {
            if (s[i] < '0' || s[i] > '9')
                return -1;
            value = value * 10 + (s[i] - '0');
        }
        s.remove_prefix(n);
        return value;
    }
    int decimalField() {
        int value = digits(2);
        return value >= 0 ? value : digits(1);
    }
    bool skipSpaces() {
        size_t first = s.size();
        while (!s.empty() && (s.front() == ' ' || (s.front() >= '\t' && s.front() <= '\r')))
            s.remove_prefix(1);
        return s.size() != first;
    }
    int fraction() {
        int value = 0, scale = 100;
        size_t i = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            value += (s[i++] - '0') * scale;
            scale /= 10;
        }
        s.remove_prefix(i);
        return i ? value : -1;
    }
    std::string_view word() {
        size_t size = 0;
        while (size < s.size()) {
            const auto letter = s[size] | 32;
            if (letter < 'a' || letter > 'z')
                break;
            ++size;
        }
        auto word = s.substr(0, size);
        s.remove_prefix(size);
        return word;
    }
};

template <bool legacy = false> double numericDate(std::string_view s, LocalTimePolicy policy) {
    Reader p{s};
    bool neg = p.take('-'), pos = !neg && p.take('+');
    int y = p.digits(neg || pos ? 6 : 4);
    if (y < 0 || (neg && y == 0))
        return NAN;
    if (neg)
        y = -y;
    int m = 1, d = 1, h = 0, min = 0, sec = 0, ms = 0, zone = 0;
    bool local = legacy;
    auto field = [&] { return legacy ? p.decimalField() : p.digits(2); };
    if (p.take('-')) {
        m = field();
        if (p.take('-'))
            d = field();
    }
    const bool hasTime = p.take(legacy ? ' ' : 'T');
    if (hasTime) {
        local = false;
        if constexpr (legacy)
            p.skipSpaces();
        h = field();
        if (!p.take(':'))
            return NAN;
        min = field();
        if (p.take(':')) {
            sec = field();
            if (p.take('.') || (policy == LocalTimePolicy::QuickJS && p.take(',')))
                ms = p.fraction();
        }
        if constexpr (legacy)
            p.skipSpaces();
    }
    if (hasTime || (policy == LocalTimePolicy::QuickJS && !p.s.empty())) {
        if (!p.take('Z')) {
            if (p.s.empty())
                local = true;
            else {
                bool minus = p.take('-');
                if (!minus && !p.take('+'))
                    return NAN;
                int a = legacy && p.s.size() == 3 && p.s[1] != ':' ? p.digits(1) : field();
                bool colon = p.take(':');
                int b = legacy && !colon && p.s.empty() ? 0 : field();
                if (a < 0 || a > 23 || b < 0 || b > 59)
                    return NAN;
                zone = (minus ? -1 : 1) * (a * 60 + b);
            }
        }
    }
    return p.s.empty() ? instant(y, m, d, h, min, sec, ms, zone, local, policy) : NAN;
}
// Fast path for the English forms produced by Date. Historical, noncanonical
// inputs retain the permissive scanner in parseDate.
double englishDate(std::string_view s, bool utc) {
    Reader p{s};
    if (s.size() < 28)
        return NAN;
    p.s.remove_prefix(3);
    if (!p.take(utc ? ", " : " "))
        return NAN;
    int d = 0;
    if (utc) {
        d = p.digits(2);
        if (!p.take(' '))
            return NAN;
    }
    int month = 0;
    while (month < 12 && !p.take(months[month]))
        ++month;
    if (month == 12 || !p.take(' '))
        return NAN;
    if (!utc) {
        d = p.digits(2);
        if (!p.take(' '))
            return NAN;
    }
    int y = 0;
    auto yend = std::from_chars(p.s.data(), p.s.data() + p.s.size(), y);
    if (yend.ec != std::errc{} || yend.ptr - p.s.data() > 7)
        return NAN;
    p.s.remove_prefix(size_t(yend.ptr - p.s.data()));
    if (!p.take(' '))
        return NAN;
    int h = p.digits(2);
    if (!p.take(':'))
        return NAN;
    int m = p.digits(2);
    if (!p.take(':'))
        return NAN;
    int sec = p.digits(2);
    if (!p.take(" GMT"))
        return NAN;
    int offset = 0;
    if (!utc) {
        bool neg = p.take('-');
        if (!neg && !p.take('+'))
            return NAN;
        int hours = p.digits(2), mins = p.digits(2);
        if (hours < 0 || hours > 23 || mins < 0 || mins > 59)
            return NAN;
        offset = (neg ? -1 : 1) * (hours * 60 + mins);
    }
    return p.s.empty() ? instant(y, month + 1, d, h, m, sec, 0, offset, false, LocalTimePolicy::Standard) : NAN;
}
bool equalDateWord(std::string_view a, std::string_view b) {
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if ((a[i] | 32) != (b[i] | 32))
            return false;
    return true;
}
int namedMonth(std::string_view word) {
    static constexpr std::array fullMonths{"January", "February", "March", "April", "May", "June",
                                          "July", "August", "September", "October", "November", "December"};
    for (size_t i = 0; i < months.size(); ++i)
        if (equalDateWord(word, months[i]) || equalDateWord(word, fullMonths[i]))
            return int(i + 1);
    return 0;
}
std::optional<int> namedOffset(std::string_view word) {
    constexpr std::pair<std::string_view, int> zones[]{
        {"Z", 0}, {"UT", 0}, {"UTC", 0}, {"GMT", 0}, {"CET", 60},
        {"EST", -300}, {"EDT", -240}, {"CST", -360}, {"CDT", -300},
        {"MST", -420}, {"MDT", -360}, {"PST", -480}, {"PDT", -420},
    };
    if (word.empty())
        return 0;
    for (const auto &[name, offset] : zones)
        if (equalDateWord(word, name))
            return offset;
    return std::nullopt;
}
struct DateComponent {
    int value = 0;
    size_t digits = 0;
    bool hasSign = false;

    bool looksLikeYear() const { return hasSign || digits > 2 || value > 31; }
    int year() const {
        return !hasSign && digits <= 2 ? value + (value < 50 ? 2000 : 1900) : value;
    }
};
std::optional<DateComponent> dateComponent(Reader &p) {
    const bool positive = p.take('+');
    if (p.s.empty() || (positive && (p.s.front() < '0' || p.s.front() > '9')))
        return std::nullopt;
    const bool negative = p.s.front() == '-';
    int value = 0;
    const auto parsed = std::from_chars(p.s.data(), p.s.data() + p.s.size(), value);
    if (parsed.ec != std::errc{} || value < -999999 || value > 999999)
        return std::nullopt;
    const auto width = size_t(parsed.ptr - p.s.data());
    const auto digits = width - size_t(negative);
    if (negative && value == 0 && digits == 6)
        return std::nullopt;
    p.s.remove_prefix(width);
    return DateComponent{value, digits, positive || negative};
}

double legacyDate(std::string_view s, LocalTimePolicy policy) {
    Reader p{s};
    p.skipSpaces();
    const auto leading = p.word();
    int month = namedMonth(leading);
    if (!leading.empty() && !month) {
        // Weekday tokens in the legacy date format do not change the date.
        if (leading.size() != 3)
            return NAN;
        p.take(',');
        if (!p.skipSpaces())
            return NAN;
    }
    std::array<DateComponent, 3> numbers{};
    size_t count = 0;
    for (int part = month ? 1 : 0; part < 3; ++part) {
        if (part) {
            if (p.take('/') || p.take('-'))
                p.skipSpaces();
            else if (!p.skipSpaces())
                return NAN;
        }
        if (auto word = p.word(); !word.empty()) {
            if (month || !(month = namedMonth(word)))
                return NAN;
        } else if (auto value = dateComponent(p)) {
            numbers[count++] = *value;
        } else {
            return NAN;
        }
    }
    const bool yearFirst = numbers[0].looksLikeYear();
    int year = numbers[yearFirst ? 0 : count - 1].year();
    const auto &day = numbers[month ? (yearFirst ? 1 : 0) : (yearFirst ? 2 : 1)];
    if (day.hasSign)
        return NAN;
    if (!month) {
        const auto &number = numbers[yearFirst ? 1 : 0];
        if (number.hasSign)
            return NAN;
        month = number.value;
    }
    bool separated = p.skipSpaces();
    int hour = 0, minute = 0, second = 0, ms = 0;
    if (separated && !p.s.empty() && p.s.front() >= '0' && p.s.front() <= '9') {
        hour = p.decimalField();
        if (!p.take(':'))
            return NAN;
        minute = p.decimalField();
        if (p.take(':')) {
            second = p.decimalField();
            if (p.take('.'))
                ms = p.fraction();
        }
        p.skipSpaces();
    } else if (!separated && !p.s.empty()) {
        return NAN;
    }
    const auto zone = p.word();
    const auto knownOffset = namedOffset(zone);
    if (!knownOffset)
        return NAN;
    p.skipSpaces();
    int offset = *knownOffset;
    const bool negative = p.take('-');
    const bool offsetPresent = negative || p.take('+');
    if (offsetPresent) {
        const auto offsetText = p.s;
        const int hours = p.decimalField();
        const bool colon = p.take(':');
        const int minutes = colon || (!p.s.empty() && p.s.front() >= '0' && p.s.front() <= '9') ? p.digits(2) : 0;
        const int sign = negative ? -1 : 1;
        if (hours < 0 || hours > 23 || minutes < 0 || minutes > 59) {
            // The legacy parser can read a signed year after a named zone.
            if (zone.empty() || colon || hours < 0 || minutes < 0 || offsetText.size() - p.s.size() != 4)
                return NAN;
            year = sign * (hours * 100 + minutes);
        } else {
            offset = sign * (hours * 60 + minutes);
        }
        p.skipSpaces();
    }
    return p.s.empty() ? instant(year, month, day.value, hour, minute, second, ms, offset,
                                zone.empty() && !offsetPresent, policy) : NAN;
}
// Non-ISO input in compatibility mode is a sequence of date, clock and
// zone fields. A named month, year or time can appear before the others.
struct LegacyDateReader {
    Reader in;
    std::optional<int> year{};
    int month = 0;
    std::array<int, 3> fields{};
    unsigned count = 0;
    int hour = 0, minute = 0, second = 0, ms = 0, offset = 0;
    bool hasTime = false, hasZone = false;

    void skipDashes() {
        while (in.take('-')) {
        }
    }

    bool zoneOffset() {
        auto trial = in;
        bool negative = trial.take('-');
        if (!negative && !trial.take('+'))
            return false;
        size_t digits = 0;
        while (digits < trial.s.size() && trial.s[digits] >= '0' && trial.s[digits] <= '9')
            ++digits;
        if (!digits)
            return false;
        const int hourDigits = digits % 2 ? 1 : 2;
        const int hours = trial.digits(hourDigits);
        int minutes = 0;
        if (digits > 2) {
            minutes = trial.digits(2);
            // Legacy numeric zones use the first HMM or HHMM group.
            trial.s.remove_prefix(digits - hourDigits - 2);
        } else if (trial.take(':')) {
            minutes = trial.digits(2);
        }
        if (hours > 23 || minutes < 0 || minutes > 59)
            return false;
        offset = (negative ? -1 : 1) * (hours * 60 + minutes);
        in = trial;
        hasZone = true;
        return true;
    }

    bool number() {
        const bool negative = in.s.front() == '-';
        if (hasTime && (negative || in.s.front() == '+') && zoneOffset())
            return true;
        auto part = dateComponent(in);
        if (!part || (negative && part->value == 0))
            return false;
        if (in.take(':')) {
            if (part->hasSign)
                return false;
            hasTime = true;
            hour = part->value;
            minute = in.decimalField();
            if (in.take(':')) {
                second = in.decimalField();
                if (in.take('.') || in.take(','))
                    ms = in.fraction();
            }
            return true;
        }
        // A long or zero field can select the year. Once it is known,
        // leading zeroes on the remaining month and day are insignificant.
        if (part->hasSign || (!year && (part->looksLikeYear() || !part->value))) {
            year = part->year();
        } else {
            if (count == fields.size())
                return false;
            fields[count++] = part->value;
        }
        skipDashes();
        return true;
    }

    bool word() {
        auto name = in.word();
        if (hasTime && (equalDateWord(name.substr(0, 2), "am") || equalDateWord(name.substr(0, 2), "pm"))) {
            if ((name[0] | 32) == 'a' && hour == 12)
                hour = 0;
            if ((name[0] | 32) == 'p' && hour < 12)
                hour += 12;
            name.remove_prefix(2);
            if (name.empty())
                return true;
        }
        if (auto id = namedMonth(name.substr(0, 3))) {
            month = id;
            skipDashes();
            return true;
        }
        if (auto zone = namedOffset(name); !name.empty() && zone) {
            offset = *zone;
            hasZone = true;
            return true;
        }
        // Unrecognized leading tokens (for example weekday names) are
        // discarded as a whole, including any embedded digits.
        if (month || year || count || hasTime)
            return false;
        const auto next = in.s.find_first_of(" /-(");
        if (next == in.s.npos)
            return false;
        in.s.remove_prefix(next);
        skipDashes();
        return true;
    }

    double parse() {
        while (!in.s.empty()) {
            if (in.take(' '))
                continue;
            if (in.take('.') || in.take('/') || in.take(',')) {
                skipDashes();
                continue;
            }
            if (in.take('(')) {
                size_t nesting = 1;
                while (!in.s.empty() && nesting) {
                    if (in.take('('))
                        ++nesting;
                    else if (in.take(')'))
                        --nesting;
                    else
                        in.s.remove_prefix(1);
                }
                if (nesting)
                    return NAN;
                continue;
            }
            const char head = in.s.front();
            const bool numeric = head == '+' || head == '-' || (head >= '0' && head <= '9');
            if (!(numeric ? number() : word()))
                return NAN;
        }
        if (!year && !count)
            return NAN;
        const unsigned available = month ? 1 : 2;
        if (!year && count > available)
            year = 2000 + fields[--count];
        if (count > available)
            return NAN;
        unsigned first = 0;
        if (!month)
            month = count ? fields[first++] : 1;
        const int day = first < count ? fields[first] : 1;
        return instant(year.value_or(2001), month, day, hour, minute, second, ms, offset,
                       !hasZone, LocalTimePolicy::QuickJS);
    }
};
} // namespace

double parseDate(std::string_view s, LocalTimePolicy policy) {
    const auto end = s.find('\0');
    if (end != s.npos) {
        if (policy != LocalTimePolicy::QuickJS)
            return NAN;
        s = s.substr(0, end);
    }
    if (s.empty())
        return NAN;
    if (s.front() == '+' || s.front() == '-' || (s.front() >= '0' && s.front() <= '9')) {
        double ms = numericDate(s, policy);
        if (!std::isnan(ms))
            return ms;
        if (policy != LocalTimePolicy::QuickJS && s.find('T') == s.npos) {
            ms = numericDate<true>(s, policy);
            if (!std::isnan(ms))
                return ms;
        }
    }
    if (policy == LocalTimePolicy::QuickJS)
        return LegacyDateReader{{s}}.parse();
    if (s.size() < 4)
        return NAN;
    bool utc = s[3] == ',';
    if (s[0] >= 'A' && s[0] <= 'Z' && s[1] >= 'a' && s[1] <= 'z' && s[2] >= 'a' && s[2] <= 'z') {
        double ms = englishDate(s, utc);
        if (!std::isnan(ms))
            return ms;
    }
    return legacyDate(s, policy);
}
} // namespace rockjs
