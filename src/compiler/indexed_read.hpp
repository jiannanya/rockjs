#pragma once
#include "compiler/window.hpp"
#include <array>
#include <cstdint>

namespace rockjs {
enum class Operator : uint8_t;

// A short expression over arguments and indexed reads. The evaluator
// may abandon any prefix: none of its accepted operations has side effects.
struct IndexedRead {
    static constexpr uint8_t arguments = 4, limit = 12;
    enum class Kind : uint8_t { Constant, Length, Element, NumericElement, ToNumber, Binary };
    struct Step {
        Kind kind;
        uint8_t x = 0, y = 0;
        Operator operation{};
        // Constant pool index, or an optional modulus input on element reads.
        int argument = -1;
    };
    WindowSite lengthSite;
    int lengthKey = -1, numberKey = -1;
    uint8_t count = 0, inputs = 0;
    // A direct read may use the receiver length as a modulus, an
    // addend, or both. The element step still owns the argument indices.
    enum class Combine : uint8_t { None, LengthFirst, LengthLast };
    uint8_t element = limit;
    Combine combine = Combine::None;
    std::array<Step, limit> steps;
};
void compileIndexedRead(Code &, const Program &);
} // namespace rockjs
