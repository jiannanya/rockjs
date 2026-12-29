#pragma once
#include <cmath>
#include <cstdint>

namespace rockjs {
inline double numericRemainder(double dividend, double divisor) {
    // Keep magnitudes and the resulting integer exactly representable in binary64.
    // A native-width integer division avoids a software 64-bit divide on 32-bit hosts.
    using Word = std::uintptr_t;
    constexpr auto limit = sizeof(Word) >= 8 ? 0x1p53 : 0x1p32;
    const auto topMagnitude = std::abs(dividend), bottomMagnitude = std::abs(divisor);
    if (topMagnitude < limit && bottomMagnitude >= 1 && bottomMagnitude < limit) {
        const auto top = Word(topMagnitude), bottom = Word(bottomMagnitude);
        if (double(top) == topMagnitude && double(bottom) == bottomMagnitude)
            return std::copysign(double(top % bottom), dividend);
    }
    return std::fmod(dividend, divisor);
}
} // namespace rockjs
