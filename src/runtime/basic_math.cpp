#include "runtime/basic_math.hpp"
#include "vm/machine.hpp"
#include <bit>
#include <cmath>

namespace rockjs {
Native basicMathNative(BasicMath operation) {
    constexpr std::array builtins{Native::Abs, Native::Floor, Native::Ceil, Native::Trunc,
                                  Native::Round, Native::Sqrt, Native::Min, Native::Max};
    return builtins[size_t(operation)];
}

double unaryMath(Native native, double value) {
    switch (native) {
    case Native::Abs:
        return std::abs(value);
    case Native::Floor:
        return std::floor(value);
    case Native::Ceil:
        return std::ceil(value);
    case Native::Trunc:
        return std::trunc(value);
    case Native::Round: {
        const auto floor = std::floor(value);
        return value >= -0.5 && value <= 0 ? std::copysign(0., value)
                                          : value - floor < 0.5 ? floor : floor + 1;
    }
    case Native::Sqrt:
        return std::sqrt(value);
    default:
        throw Error("invalid unary Math operation");
    }
}

double selectMathExtremum(bool maximum, double current, double value) {
    if (maximum ? (value > current || (value == 0 && current == 0 && !std::signbit(value)))
                : (value < current || (value == 0 && current == 0 && std::signbit(value))))
        return value;
    return current;
}

double evaluateBasicMath(BasicMath operation, double first, double second) {
    if (operation <= BasicMath::Sqrt)
        return unaryMath(basicMathNative(operation), first);
    return std::isnan(first) || std::isnan(second)
               ? NAN
               : selectMathExtremum(operation == BasicMath::Max, first, second);
}

int32_t multiplyInt32(double first, double second) {
    return std::bit_cast<int32_t>(uint32_t(uint32(first) * uint32(second)));
}

std::optional<Value> Machine::fastNumericMath(Native native, std::span<const Value> args) {
    if (native == Native::MathIMul) {
        if (args.size() < 2 || !args[0].is(Tag::Number) || !args[1].is(Tag::Number))
            return {};
        return Value::number(multiplyInt32(args[0].asNumber(), args[1].asNumber()));
    }
    if (native <= Native::Sqrt) {
        if (args.empty())
            return Value::constant(NAN);
        if (!args.front().is(Tag::Number))
            return {};
        return Value::number(unaryMath(native, args.front().asNumber()), heap);
    }
    const bool maximum = native == Native::Max;
    double result = maximum ? -INFINITY : INFINITY;
    bool nan = false;
    for (auto argument : args) {
        if (!argument.is(Tag::Number))
            return {};
        double value = argument.asNumber();
        nan |= std::isnan(value);
        result = selectMathExtremum(maximum, result, value);
    }
    return Value::number(nan ? NAN : result, heap);
}
} // namespace rockjs
