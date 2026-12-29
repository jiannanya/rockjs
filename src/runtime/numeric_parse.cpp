#include "frontend/lexer.hpp"
#include "runtime/decimal_parse.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <cmath>
#include <type_traits>
namespace rockjs {
bool jsWhitespace(char16_t c) {
    return (c >= 9 && c <= 13) || c == 32 || c == 160 || c == 0xfeff || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f ||
           c == 0x3000;
}
namespace {
template<class Unit> std::basic_string_view<Unit> trimNumericPrefix(std::basic_string_view<Unit> s) {
    while (!s.empty() && jsWhitespace(std::make_unsigned_t<Unit>(s.front())))
        s.remove_prefix(1);
    return s;
}
bool decimalDigit(unsigned c) { return c >= '0' && c <= '9'; }

template<class Unit> double parseFloatPrefix(std::basic_string_view<Unit> text) {
    auto s = trimNumericPrefix(text);
    const bool negative = s.starts_with('-');
    if (negative || s.starts_with('+'))
        s.remove_prefix(1);
    constexpr std::string_view infinity = "Infinity";
    if (std::ranges::equal(s.substr(0, infinity.size()), infinity))
        return negative ? -INFINITY : INFINITY;
    size_t i = 0;
    while (i < s.size() && decimalDigit(s[i]))
        ++i;
    size_t digits = i;
    if (i < s.size() && s[i] == '.') {
        ++i;
        const auto first = i;
        while (i < s.size() && decimalDigit(s[i]))
            ++i;
        digits += i - first;
    }
    if (!digits)
        return NAN;
    if (i < s.size() && (s[i] == 'E' || s[i] == 'e')) {
        const auto exp = i++;
        if (i < s.size() && (s[i] == '+' || s[i] == '-'))
            ++i;
        const auto first = i;
        while (i < s.size() && decimalDigit(s[i]))
            ++i;
        if (i == first)
            i = exp;
    }
    const auto value = parseDecimalNumber(s.substr(0, i));
    return negative ? -value : value;
}

template <class Unit> double parseIntPrefix(std::basic_string_view<Unit> text, uint32_t radix) {
    if (radix && (radix < 2 || radix > 36))
        return NAN;
    auto s = trimNumericPrefix(text);
    const bool negative = s.starts_with('-');
    if (negative || s.starts_with('+'))
        s.remove_prefix(1);
    if ((!radix || radix == 16) && s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        radix = 16;
        s.remove_prefix(2);
    }
    if (!radix)
        radix = 10;
    const auto cutoff = UINT64_MAX / radix, last = UINT64_MAX % radix;
    uint64_t small = 0;
    BigInt large;
    bool wide = false, consumed = false;
    for (auto c : s) {
        unsigned d = decimalDigit(c)        ? unsigned(c - '0')
                     : c >= 'a' && c <= 'z' ? unsigned(c - 'a' + 10)
                     : c >= 'A' && c <= 'Z' ? unsigned(c - 'A' + 10)
                                            : 36;
        if (d >= radix)
            break;
        consumed = true;
        if (!wide && (small < cutoff || (small == cutoff && d <= last))) {
            small = small * radix + d;
            continue;
        }
        if (!wide) {
            large = BigInt(small);
            wide = true;
        }
        large.appendRadixDigit(radix, d);
        if (large.bits() > 1024)
            return negative ? -INFINITY : INFINITY;
    }
    const double result = !consumed ? NAN : wide ? large.toDouble() : double(small);
    return negative ? -result : result;
}
} // namespace

Value Machine::parseNumeric(Native n, std::span<const Value> args) {
    const auto input = args.empty() ? Value{} : args[0];
    const bool floating = n == Native::ParseFloat;
    auto *string = input.is(Tag::String) ? input.stringCell() : nullptr;
    // Coerce the first argument before the radix can run user code.
    const auto source = string ? std::u16string{} : toString(input);
    const auto radix = !floating && args.size() > 1 ? uint32(number(args[1])) : 0;
    auto parse = [&](const auto units) {
        return Value::constant(floating ? parseFloatPrefix(units) : parseIntPrefix(units, radix));
    };
    if (!string)
        return parse(std::u16string_view(source));
    if (auto latin = string->latin1View())
        return parse(*latin);
    std::u16string scratch;
    return parse(string->view(scratch));
}
} // namespace rockjs
