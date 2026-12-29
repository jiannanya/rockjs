#include "frontend/lexer.hpp"
#include "runtime/calendar.hpp"
#include "runtime/object_payload.hpp"
#include "vm/agent.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
#include <ctime>
namespace rockjs {
using N = Native;
namespace {
LocalTimePolicy localTimePolicy(const Agent &agent) {
    return agent.quickJSCompatibility ? LocalTimePolicy::QuickJS : LocalTimePolicy::Standard;
}
} // namespace
std::optional<Value> Machine::dateRoundTrip(Value parse, Value format, Value receiver) {
    if (frames.size() > 256 || protectedDepth > 256 || hasNativeStackLimit() ||
        !receiver.is(Tag::Object) || receiver.object()->flavor != Flavor::Date ||
        !parse.is(Tag::Object) || parse.object()->flavor != Flavor::Native ||
        parse.object()->functionIndex() != int(N::DateParse) ||
        !format.is(Tag::Object) || format.object()->flavor != Flavor::Native ||
        !usesCurrentRealm(parse.object()) || !usesCurrentRealm(format.object()))
        return {};
    const auto ms = payload<DateObject>(receiver.object());
    const auto method = Native(format.object()->functionIndex());
    if (method == N::ISOText && std::isfinite(ms))
        return Value::number(ms, heap);
    if (method == N::UTCText)
        return Value::number(std::floor(ms / 1000) * 1000, heap);
    if (method == N::DateText)
        if (auto parsed = parseLocalDateRoundTrip(ms, localTimePolicy(agent)))
            return Value::number(*parsed, heap);
    return {};
}
Value Machine::constructNumericDate(double milliseconds) {
    // Direct construction uses the intrinsic Date prototype. A different
    // new.target goes through the general constructor path.
    return obj(heap.makeDateObject(intrinsicPrototype(N::Date), clipDate(milliseconds)));
}
double Machine::parseDateValue(Value value) {
    if (value.is(Tag::String)) {
        if (auto *cell = value.stringCell(); cell == lastFormattedDate.string)
            return lastFormattedDate.number;
        if (auto ascii = value.stringCell()->asciiView())
            return parseDate(*ascii, localTimePolicy(agent));
    }
    return parseDate(key(value), localTimePolicy(agent));
}
Value Machine::formatDateValue(double milliseconds, DateFormat format) {
    UtcDateText *cached = nullptr;
    int64_t seconds = 0;
    // UTC output contains whole seconds and is independent of the host time zone.
    if (format == DateFormat::UTC && std::isfinite(milliseconds)) {
        seconds = int64_t(std::floor(milliseconds / 1000));
        const auto bits = uint64_t(seconds);
        cached = &utcDateStrings[bits ^ (bits >> 32)];
        if (cached->string && cached->seconds == seconds) {
            lastFormattedDate = {cached->string, double(seconds) * 1000};
            return Value::stringReference(cached->string);
        }
    }
    double parsed;
    DateTextBuffer buffer;
    auto *value = heap.makeString(formatDate(milliseconds, format, buffer, &parsed, localTimePolicy(agent)));
    heap.chargeStorage(value->ownedBackingBytes());
    // The emitted ISO and GMT forms contain an explicit time zone.
    if (!std::isnan(parsed))
        lastFormattedDate = {value, parsed};
    if (cached)
        *cached = {seconds, value};
    return Value::stringReference(value);
}
Value Machine::dateBuiltin(Native n, Value self, std::span<const Value> args, bool construct,
                           Object *newTarget) {
    const auto policy = localTimePolicy(agent);
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    auto dateValue = [&]() -> double & {
        if (!self.is(Tag::Object) || self.object()->flavor != Flavor::Date)
            error("TypeError", "invalid date receiver");
        return payload<DateObject>(self.object());
    };
    auto readFields = [&](DateFields &parts, size_t start, size_t requiredAndOptional) {
        size_t count = std::max<size_t>(1, std::min(args.size(), requiredAndOptional));
        for (size_t i = 0; i < count; ++i)
            parts[start + i] = std::trunc(number(arg(i)));
    };
    if ((n >= N::SetFullYear && n <= N::SetUTCMilliseconds) || n == N::SetYear) {
        double &time = dateValue();
        double original = time;
        bool utc = n >= N::SetUTCFullYear && n <= N::SetUTCMilliseconds;
        size_t first =
            n == N::SetYear ? 0 : size_t(int(n) - int(utc ? N::SetUTCFullYear : N::SetFullYear));
        // An invalid base for a year setter uses wall-clock epoch fields, even in local time.
        auto parts = std::isfinite(original) ? dateFields(original, utc, policy) : DateFields{1970, 0, 1};
        size_t count = n == N::SetYear ? 1 : (first < 3 ? 3 : 7) - first;
        readFields(parts, first, count);
        if (!std::isfinite(original) && first != 0)
            return Value::number(NAN, heap);
        if (n == N::SetYear && parts[0] >= 0 && parts[0] <= 99)
            parts[0] += 1900;
        time = makeDate(parts, utc, policy);
        return Value::number(time, heap);
    }
    if (n >= N::GetFullYear && n <= N::GetUTCMilliseconds) {
        auto ms = dateValue();
        if (!std::isfinite(ms))
            return Value::number(NAN, heap);
        bool utc = n >= N::GetUTCFullYear;
        auto sec = std::floor(ms / 1000);
        auto t = calendar(ms, utc, policy);
        switch (int(n) - int(utc ? N::GetUTCFullYear : N::GetFullYear)) {
        case 0:
            return Value::number(t.tm_year + 1900);
        case 1:
            return Value::number(t.tm_mon);
        case 2:
            return Value::number(t.tm_mday);
        case 3:
            return Value::number(t.tm_wday);
        case 4:
            return Value::number(t.tm_hour);
        case 5:
            return Value::number(t.tm_min);
        case 6:
            return Value::number(t.tm_sec);
        default:
            return Value::number(ms - 1000 * sec, heap);
        }
    }
    switch (n) {
    case N::DateNow:
        return Value::number(currentTimeMilliseconds(), heap);
    case N::Date: {
        if (!construct)
            return formatDateValue(currentTimeMilliseconds(), DateFormat::Local);
        double ms;
        if (args.empty())
            ms = currentTimeMilliseconds();
        else if (args.size() == 1) {
            auto value = arg(0);
            if (value.is(Tag::Object) && value.object()->flavor == Flavor::Date)
                ms = payload<DateObject>(value.object());
            else {
                value = primitive(value);
                ms = value.is(Tag::String) ? parseDateValue(value) : number(value);
            }
        } else {
            DateFields parts{0, 0, 1};
            readFields(parts, 0, parts.size());
            if (parts[0] >= 0 && parts[0] <= 99)
                parts[0] += 1900;
            ms = makeDate(parts, false, policy);
        }
        auto *prototype = newTarget ? prototypeFromConstructor(newTarget, N::Date) : intrinsicPrototype(N::Date);
        return obj(heap.makeDateObject(prototype, clipDate(ms)));
    }
    case N::DateUTC: {
        DateFields parts{0, 0, 1};
        readFields(parts, 0, parts.size());
        if (parts[0] >= 0 && parts[0] <= 99)
            parts[0] += 1900;
        return Value::number(makeDate(parts, true, policy), heap);
    }
    case N::SetTime: {
        auto &milliseconds = dateValue();
        milliseconds = clipDate(number(arg(0)));
        return Value::number(milliseconds, heap);
    }
    case N::GetTimezoneOffset:
        return Value::number(timezoneOffset(dateValue(), policy), heap);
    case N::GetYear: {
        auto ms = dateValue();
        return Value::number(std::isfinite(ms) ? dateFields(ms, false, policy)[0] - 1900 : NAN, heap);
    }
    case N::DateJSON: {
        auto receiver = obj(toObject(self));
        auto value = primitive(receiver, "number");
        if (value.is(Tag::Number) && !std::isfinite(value.asNumber()))
            return Value::null();
        return call(get(receiver, "toISOString"), receiver, {});
    }
    case N::DatePrimitive: {
        if (!self.is(Tag::Object))
            error("TypeError", "invalid date receiver");
        bool numeric = arg(0).is(Tag::String) && arg(0).string() == u"number";
        if (!numeric &&
            !(arg(0).is(Tag::String) && (arg(0).string() == u"default" || arg(0).string() == u"string")))
            error("TypeError", "invalid primitive hint");
        for (auto k : {numeric ? "valueOf" : "toString", numeric ? "toString" : "valueOf"}) {
            auto f = get(self, k);
            if (f.is(Tag::Object) && f.object()->callable()) {
                auto v = call(f, self, {});
                if (!v.is(Tag::Object))
                    return v;
            }
        }
        error("TypeError", "cannot convert date");
    }
    case N::DateLocale:
    case N::DateLocaleDay:
    case N::DateLocaleTime:
    case N::UTCText:
    case N::DateText:
    case N::DateDayText:
    case N::DateTimeText:
    case N::ISOText:
    case N::DateTime: {
        double ms = dateValue();
        if (n == N::DateTime)
            return Value::number(ms, heap);
        if (!std::isfinite(ms)) {
            if (n == N::ISOText)
                error("RangeError", "invalid date");
            return text("Invalid Date");
        }
        DateFormat format = n == N::ISOText          ? DateFormat::ISO
                            : n == N::DateDayText    ? DateFormat::Day
                            : n == N::DateTimeText   ? DateFormat::Time
                            : n == N::UTCText        ? DateFormat::UTC
                            : n == N::DateLocale     ? DateFormat::Locale
                            : n == N::DateLocaleDay  ? DateFormat::LocaleDay
                            : n == N::DateLocaleTime ? DateFormat::LocaleTime
                                                     : DateFormat::Local;
        return formatDateValue(ms, format);
    }
    default:
        error("TypeError", "invalid builtin");
    }
}
} // namespace rockjs
