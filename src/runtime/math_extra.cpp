#include "runtime/basic_math.hpp"
#include "vm/machine.hpp"
#include <array>
#include <bit>
#include <cmath>

namespace rockjs {
namespace {
// Each binary64 value is an integer multiple of 2^-1074. A sum of
// fewer than 2^53 maximum finite values fits in 2,151 bits.
struct Magnitude {
    static constexpr unsigned width = 34;
    std::array<uint64_t, width> words{};

    void addWord(size_t i, uint64_t value) {
        while (value) {
            auto old = words[i];
            auto sum = old + value;
            words[i++] = sum;
            value = sum < old;
        }
    }
    void addDouble(double value) {
        auto bits = std::bit_cast<uint64_t>(value);
        unsigned exponent = (bits >> 52) & 0x7ff;
        uint64_t fraction = bits & ((UINT64_C(1) << 52) - 1);
        unsigned shift = exponent ? exponent - 1 : 0;
        if (exponent)
            fraction |= UINT64_C(1) << 52;
        unsigned word = shift / 64, offset = shift % 64;
        addWord(word, fraction << offset);
        if (offset)
            addWord(word + 1, fraction >> (64 - offset));
    }
    int compare(const Magnitude &other) const {
        for (size_t i = width; i-- > 0;)
            if (words[i] != other.words[i])
                return words[i] < other.words[i] ? -1 : 1;
        return 0;
    }
    void subtract(const Magnitude &other) {
        bool borrow = false;
        for (size_t i = 0; i < width; ++i) {
            auto old = words[i];
            auto amount = other.words[i];
            words[i] = old - amount - borrow;
            borrow = old < amount || (old == amount && borrow);
        }
    }
    bool below(unsigned bit) const {
        auto whole = bit / 64, offset = bit % 64;
        for (size_t i = 0; i < whole; ++i)
            if (words[i])
                return true;
        return (words[whole] & ((UINT64_C(1) << offset) - 1)) != 0;
    }
    bool bit(unsigned index) const {
        return (words[index / 64] >> (index % 64)) & 1;
    }
    double rounded() const {
        unsigned high = width - 1;
        while (high && !words[high])
            --high;
        unsigned bits = high * 64 + std::bit_width(words[high]);
        unsigned shift = bits > 53 ? bits - 53 : 0;
        unsigned word = shift / 64, offset = shift % 64;
        auto mantissa = words[word] >> offset;
        if (offset && word + 1 < width)
            mantissa |= words[word + 1] << (64 - offset);
        if (shift && bit(shift - 1) && (below(shift - 1) || (mantissa & 1)))
            ++mantissa;
        return std::ldexp(double(mantissa), int(shift) - 1074);
    }
};
} // namespace

Value Machine::extraMath(Native n, std::span<const Value> args) {
    using N = Native;
    auto arg = [&](size_t i) { return i < args.size() ? args[i] : Value{}; };
    if (n == N::MathSumPrecise) {
        Magnitude plus, minus;
        auto *iter = iterator(arg(0));
        bool nan = false, posInfinity = false, negInfinity = false, onlyNegativeZero = true;
        uint64_t count = 0;
        Value item;
        while (advance(iter, item)) {
            if (count++ == 9007199254740991) {
                closeAfterThrow(iter);
                error("RangeError", "sum iterator is too long");
            }
            if (!item.is(Tag::Number)) {
                closeAfterThrow(iter);
                error("TypeError", "sumPrecise requires numbers");
            }
            double value = item.asNumber();
            bool negative = std::signbit(value);
            if (std::isnan(value))
                nan = true;
            else if (std::isinf(value))
                (negative ? negInfinity : posInfinity) = true;
            else if (value || !negative) {
                onlyNegativeZero = false;
                (negative ? minus : plus).addDouble(value);
            }
        }
        if (nan || (posInfinity && negInfinity))
            return Value::constant(NAN);
        if (posInfinity || negInfinity)
            return Value::constant(posInfinity ? INFINITY : -INFINITY);
        if (onlyNegativeZero)
            return Value::constant(-0.);
        if (plus.compare(minus) >= 0) {
            plus.subtract(minus);
            return Value::constant(plus.rounded());
        }
        minus.subtract(plus);
        return Value::constant(-minus.rounded());
    }
    if (n == N::MathHypot) {
        double norm = 0;
        for (auto value : args)
            norm = std::hypot(norm, number(value));
        return Value::number(norm, heap);
    }
    double first = number(arg(0));
    switch (n) {
    case N::MathClz32:
        return Value::number(std::countl_zero(uint32(first)));
    case N::MathF16Round:
        return Value::number(decodeHalf(encodeHalf(first)), heap);
    case N::MathSign:
        return Value::number(!first || std::isnan(first) ? first : std::copysign(1., first), heap);
    case N::MathFRound:
        return Value::number(float(first), heap);
    case N::MathIMul:
        return Value::number(multiplyInt32(first, number(arg(1))));
    default:
        error("InternalError", "unknown Math method");
    }
}
} // namespace rockjs
