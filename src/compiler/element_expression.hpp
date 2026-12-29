#pragma once
#include "compiler/bytecode.hpp"

namespace rockjs {
// Small, straight-line callbacks are inspected once per array operation.
// The plan and its operand cache live on the native stack, never in Code.
struct ElementExpression {
    enum : uint8_t { Accumulator, Element, Index, FirstInput, FirstResult = FirstInput + 4,
                     Capacity = FirstResult + 4, None = 255 };
    struct Step {
        Operator op;
        uint8_t left, right;
    };
    // Depth zero denotes a numeric literal. Positive depths are relative
    // to the callback frame, which is elided during expression evaluation.
    std::array<Location, FirstResult - FirstInput> inputs;
    std::array<Step, Capacity - FirstResult> steps;
    uint8_t inputCount = 0, stepCount = 0, result = None, store = None;

    bool compile(const Code &, bool reduce, bool allowStore, int *field = nullptr);
};
} // namespace rockjs
