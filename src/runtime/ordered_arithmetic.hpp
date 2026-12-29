#pragma once
#include <cmath>

namespace rockjs {
// Reordering commutative operands can change the NaN payload that a second
// view of a floating point array observes. With a NaN on the left, native
// subtraction propagates NaNs in operand order, including the platform's
// rule for signaling inputs. It cannot be commuted by the optimizer.
inline double orderedAdd(double a, double b) {
    if (std::isnan(a)) [[unlikely]]
        return a - b;
    return a + b;
}

inline double orderedMultiply(double a, double b) {
    if (std::isnan(a)) [[unlikely]]
        return a - b;
    return a * b;
}
} // namespace rockjs
