#pragma once
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>

namespace rockjs {
// ToUint32 truncates first and reduces modulo 2^32. A magnitude check
// keeps all casts within int64_t, including for NaN and infinities.
inline uint32_t uint32(double n) {
    if (std::fabs(n) < 0x1p63) [[likely]]
        return uint32_t(int64_t(n));

    // A binary64 with exponent e >= 63 is already integral. Its leading
    // bit is above the low word. At e >= 84 even the least significant
    // bit is outside that word. This also covers both non-finite cases.
    static_assert(std::numeric_limits<double>::is_iec559 && std::numeric_limits<double>::digits == 53);
    const auto bits = std::bit_cast<uint64_t>(n);
    const unsigned exponent = unsigned(bits >> 52) & 0x7ff;
    const unsigned shift = exponent - (1023 + 52);
    if (shift >= 32)
        return 0;
    const uint32_t low = uint32_t(bits) << shift;
    return bits >> 63 ? 0u - low : low;
}
} // namespace rockjs
