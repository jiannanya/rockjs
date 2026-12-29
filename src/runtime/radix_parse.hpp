#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <string_view>

namespace rockjs {
inline constexpr auto radixDigits = [] {
    std::array<int8_t, 128> digits{};
    digits.fill(-1);
    for (int i = 0; i < 10; ++i)
        digits['0' + i] = int8_t(i);
    for (int i = 0; i < 6; ++i)
        digits['a' + i] = digits['A' + i] = int8_t(10 + i);
    return digits;
}();

constexpr int radixDigit(unsigned unit) {
    return unit < radixDigits.size() ? radixDigits[unit] : -1;
}

// The radix is 2, 8 or 16. The lexer validates separators before requesting their omission.
template <bool omitSeparators = false, class Char>
double parseRadixNumber(std::basic_string_view<Char> digits, unsigned radix) {
    constexpr unsigned precision = 53, retainedBits = precision + 1, maxLength = 1024;
    const unsigned width = std::countr_zero(radix);
    if (digits.size() <= precision / width) {
        uint64_t value = 0;
        unsigned seen = 0;
        for (const auto unit : digits) {
            if constexpr (omitSeparators)
                if (unit == '_')
                    continue;
            const auto digit = unsigned(radixDigit(unit));
            seen |= digit;
            value = (value << width) | digit;
        }
        // For a power-of-two radix every invalid digit sets a bit outside
        // the digit mask. Short inputs only need a single validity check.
        return seen < radix ? double(value) : std::numeric_limits<double>::quiet_NaN();
    }
    uint64_t prefix = 0;
    unsigned length = 0;
    bool sticky = false;
    for (const auto unit : digits) {
        if constexpr (omitSeparators)
            if (unit == '_')
                continue;
        const int digit = radixDigit(unit);
        if (digit < 0 || unsigned(digit) >= radix)
            return std::numeric_limits<double>::quiet_NaN();
        if (length == 0) {
            prefix = digit;
            length = std::bit_width(unsigned(digit));
        } else if (length + width <= retainedBits) {
            prefix = (prefix << width) | unsigned(digit);
            length += width;
        } else {
            const auto discarded = length < retainedBits ? length + width - retainedBits : width;
            prefix = (prefix << (width - discarded)) | (unsigned(digit) >> discarded);
            sticky |= (unsigned(digit) & ((1u << discarded) - 1)) != 0;
            length = std::min(length + width, maxLength + 1);
        }
    }
    if (length <= precision)
        return double(prefix);
    if (length > maxLength)
        return std::numeric_limits<double>::infinity();

    // Round once to nearest, using even significands for midpoint ties.
    uint64_t significand = prefix >> 1;
    if ((prefix & 1) && (sticky || (significand & 1)))
        ++significand;
    if (significand == (uint64_t{1} << precision)) {
        significand >>= 1;
        ++length;
    }
    const auto biasedExponent = uint64_t(length - 1 + 1023);
    constexpr auto fractionMask = (uint64_t{1} << (precision - 1)) - 1;
    return std::bit_cast<double>((biasedExponent << (precision - 1)) | (significand & fractionMask));
}
} // namespace rockjs
