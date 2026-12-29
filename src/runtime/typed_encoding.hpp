#pragma once
#include "runtime/data_view.hpp"
#include "runtime/typed_array.hpp"
#include <cstdlib>

namespace rockjs {
inline uint8_t clampUint8(double n) {
#if defined(__clang__) && (defined(__aarch64__) || defined(__SSE4_1__))
#if __has_builtin(__builtin_roundeven)
    // Round-to-even is independent of the host rounding mode. A comparison
    // after rounding maps even a signaling NaN to zero before the cast.
    const double rounded = __builtin_roundeven(n);
    const double nonnegative = rounded > 0 ? rounded : 0;
    return uint8_t(nonnegative < 255 ? nonnegative : 255);
#endif
#endif
    if (!(n > 0))
        return 0;
    if (n >= 255)
        return 255;
    int k = int(n);
    if (n - k > .5 || (n - k == .5 && (k & 1)))
        ++k;
    return uint8_t(k);
}

// Scalar and bulk writes share the same conversion. A bulk operation can
// dispatch on the destination once, outside its element loop.
template <class F> void withNumericEncoder(ElementType type, F action) {
    switch (type) {
    case ElementType::I8:
    case ElementType::U8:
        return action([](double x) { return uint8_t(uint32(x)); });
    case ElementType::Clamped:
        return action(clampUint8);
    case ElementType::I16:
    case ElementType::U16:
        return action([](double x) { return uint16_t(uint32(x)); });
    case ElementType::I32:
    case ElementType::U32:
        return action([](double x) { return uint32(x); });
    case ElementType::F32:
        return action([](double x) { return float(x); });
    case ElementType::F64:
        return action([](double x) { return x; });
    case ElementType::F16:
        return action(encodeHalf);
    case ElementType::BigI64:
    case ElementType::BigU64:
        std::abort();
    }
}
} // namespace rockjs
