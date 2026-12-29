#include "frontend/lexer.hpp"
#include "runtime/host_module.hpp"
#include "runtime/host_text.hpp"
#include "runtime/utf16.hpp"
#include "vm/machine.hpp"
#include <array>
#include <bit>
#include <climits>
#include <cstdio>

namespace rockjs {
std::string Machine::formatHost(std::span<const Value> args) {
    if (args.empty())
        return {};
    const auto format = key(args.front());
    std::string output;
    size_t at = 0, argument = 1;
    constexpr auto limit = 3 * String::maxLength;
    auto required = [&] {
        if (argument == args.size())
            error("ReferenceError", "missing argument for conversion specifier");
        return args[argument++];
    };
    auto decimal = [&] {
        if (at < format.size() && format[at] == '*') {
            ++at;
            return int64_t(int32_t(uint32(number(required()))));
        }
        int64_t value = 0;
        while (at < format.size() && format[at] >= '0' && format[at] <= '9') {
            value = value * 10 + (format[at++] - '0');
            if (value > INT_MAX)
                error("RangeError", "format width or precision exceeds its limit");
        }
        return value;
    };
    auto checkedSize = [&](size_t count) {
        if (count > limit - output.size())
            error("RangeError", "formatted string is too long");
    };
    while (at < format.size()) {
        auto next = format.find('%', at);
        if (next == format.npos)
            next = format.size();
        checkedSize(next - at);
        output.append(format, at, next - at);
        if (next == format.size())
            break;
        at = next + 1;
        std::string spec("%");
        constexpr std::string_view flags = "-+ #0";
        auto addFlag = [&](char flag) {
            if (spec.find(flag) == spec.npos)
                spec += flag;
        };
        while (at < format.size() && flags.find(format[at]) != flags.npos)
            addFlag(format[at++]);
        auto width = decimal();
        int64_t precision = -1;
        if (at < format.size() && format[at] == '.') {
            ++at;
            precision = decimal();
            if (precision < 0) {
                width = precision;
                precision = 0;
            }
        }
        if (width < 0) {
            addFlag('-');
            width = -width;
        }
        const bool wideInteger = at < format.size() && format[at] == 'l';
        if (wideInteger)
            ++at;
        const char type = at < format.size() ? format[at++] : 0;
        if (type == '%') {
            checkedSize(1);
            output += '%';
            continue;
        }
        constexpr std::string_view integers = "diuoxX";
        constexpr std::string_view floating = "eEfFgGaA";
        const bool integer = integers.find(type) != integers.npos;
        if (!integer && type != 'c' && type != 's' && floating.find(type) == floating.npos)
            error("TypeError", "invalid conversion specifier in format string");
        const auto value = required();
        if (type == 'c') {
            char32_t point = 0;
            if (value.is(Tag::String)) {
                auto chars = value.stringCell()->view();
                if (!chars.empty())
                    point = utf16Point(chars, 0);
            } else {
                point = uint32(number(value));
                if (point > 0x10ffff)
                    point = 0xfffd;
            }
            std::u16string code;
            appendHostPoint(code, point);
            auto bytes = utf8(code);
            checkedSize(bytes.size());
            output += bytes;
            continue;
        }
        if (width > INT_MAX || precision > int64_t(limit))
            error("RangeError", "format width or precision exceeds its limit");
        checkedSize(size_t(width));
        if (width)
            spec += std::to_string(width);
        if (precision >= 0) {
            spec += '.';
            spec += std::to_string(precision);
        }
        if (integer)
            spec += "ll";
        spec += type;
        // Only the typed conversions above reach the native formatter.
        auto appendValue = [&](auto native) {
            std::array<char, 128> small;
            const auto count = std::snprintf(small.data(), small.size(), spec.c_str(), native);
            if (count < 0)
                error("RangeError", "native formatting failed");
            checkedSize(size_t(count));
            if (size_t(count) < small.size()) {
                output.append(small.data(), size_t(count));
            } else {
                const auto start = output.size();
                output.resize(start + size_t(count) + 1);
                std::snprintf(output.data() + start, size_t(count) + 1, spec.c_str(), native);
                output.pop_back();
            }
        };
        if (type == 's') {
            const auto text = key(value);
            appendValue(text.c_str());
        } else if (integer) {
            const uint64_t bits = value.is(Tag::BigInt) ? value.big().low64()
                               : wideInteger ? uint64_t(hostInt64(number(value))) : uint32(number(value));
            if (type == 'd' || type == 'i') {
                const auto signedValue = wideInteger ? std::bit_cast<int64_t>(bits) : int32_t(uint32_t(bits));
                appendValue(static_cast<long long>(signedValue));
            } else {
                appendValue(static_cast<unsigned long long>(wideInteger ? bits : uint32_t(bits)));
            }
        } else {
            appendValue(number(value));
        }
    }
    return output;
}

Value Machine::formatHostString(std::span<const Value> args) {
    return hostOwnedText(formatHost(args));
}
} // namespace rockjs
