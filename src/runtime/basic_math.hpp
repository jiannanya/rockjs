#pragma once
#include <array>
#include <cstdint>
#include <string_view>

namespace rockjs {
enum class Native;

enum class BasicMath : uint8_t { Abs, Floor, Ceil, Trunc, Round, Sqrt, Min, Max };
inline constexpr std::array<std::string_view, 8> basicMathNames{
    "abs", "floor", "ceil", "trunc", "round", "sqrt", "min", "max"};

Native basicMathNative(BasicMath);
double evaluateBasicMath(BasicMath, double, double);
double unaryMath(Native, double);
double selectMathExtremum(bool maximum, double current, double value);
int32_t multiplyInt32(double, double);
} // namespace rockjs
