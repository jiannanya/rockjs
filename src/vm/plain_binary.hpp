#pragma once
#include "runtime/numeric_remainder.hpp"
#include "vm/machine.hpp"
#include <bit>

namespace rockjs {
// Both operands are untagged doubles. Coercions, instanceof and in must
// stay with the caller so a failing operation has the right source line.
inline Value Machine::plainBinary(Operator op, Value x, Value y) {
    assert(op <= Operator::Ge && x.plainNumber() && y.plainNumber());
    if (program.quickJSCompatibility && op <= Operator::Power) [[unlikely]]
        return numberBinary(op, x, y);
    double a = x.asNumber(), b = y.asNumber();
    switch (op) {
    case Operator::Plus:
        return Value::number(a + b, heap);
    case Operator::Minus:
        return Value::number(a - b, heap);
    case Operator::Times:
        return Value::number(a * b, heap);
    case Operator::Divide:
        return Value::number(a / b, heap);
    case Operator::Mod:
        return Value::number(numericRemainder(a, b), heap);
    case Operator::And:
        return Value::number(std::bit_cast<int32_t>(uint32(a) & uint32(b)));
    case Operator::Or:
        return Value::number(std::bit_cast<int32_t>(uint32(a) | uint32(b)));
    case Operator::Xor:
        return Value::number(std::bit_cast<int32_t>(uint32(a) ^ uint32(b)));
    case Operator::Eq:
    case Operator::StrictEq:
        return Value::boolean(a == b);
    case Operator::Ne:
    case Operator::StrictNe:
        return Value::boolean(a != b);
    case Operator::Lt:
        return Value::boolean(a < b);
    case Operator::Le:
        return Value::boolean(a <= b);
    case Operator::Gt:
        return Value::boolean(a > b);
    case Operator::Ge:
        return Value::boolean(a >= b);
    default:
        return numberBinary(op, a, b);
    }
}
} // namespace rockjs
