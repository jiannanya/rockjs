#include "frontend/lexer.hpp"
#include "vm/machine.hpp"
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <type_traits>
namespace rockjs {
namespace {
template <typename Unit> std::basic_string_view<Unit> trimIntegerText(std::basic_string_view<Unit> input) {
    auto isSpace = [](Unit unit) { return jsWhitespace(static_cast<std::make_unsigned_t<Unit>>(unit)); };
    while (!input.empty() && isSpace(input.front()))
        input.remove_prefix(1);
    while (!input.empty() && isSpace(input.back()))
        input.remove_suffix(1);
    return input;
}

std::optional<BigInt> parseBigIntText(std::u16string_view input) {
    input = trimIntegerText(input);
    // Short ASCII integer spellings fit locally even when the original string is UTF-16.
    std::array<char, 64> shortText;
    std::string longText;
    if (input.size() > shortText.size())
        longText.resize(input.size());
    auto *text = input.size() <= shortText.size() ? shortText.data() : longText.data();
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] > 127)
            return {};
        text[i] = static_cast<char>(input[i]);
    }
    return BigInt::parse(std::string_view(text, input.size()));
}

std::optional<BigInt> parseBigIntString(String &input) {
    std::string latin;
    if (auto view = input.latin1View(latin))
        return BigInt::parse(trimIntegerText(*view));
    std::u16string wide;
    return parseBigIntText(input.view(wide));
}

std::optional<int64_t> storedWord(Value value) {
    if (value.isInlineBigInt())
        return value.asInlineBigInt();
    if (value.isWordBigInt())
        return value.wordInteger()->value;
    return {};
}
} // namespace

Value Machine::integralBigInt(double n) {
    if (n >= -Value::inlineBigIntLimit && n < Value::inlineBigIntLimit)
        return Value::inlineBigInt(int64_t(n));
    return big(BigInt::fromInteger(n));
}

Value Machine::parseBigInt(std::u16string_view input) {
    auto result = parseBigIntText(input);
    if (!result)
        error("SyntaxError", "invalid BigInt string");
    return big(std::move(*result));
}

Value Machine::toBigInt(Value v) {
    v = primitive(v, "number");
    if (v.is(Tag::BigInt))
        return v;
    if (v.is(Tag::Boolean))
        return Value::inlineBigInt(v.asBoolean());
    if (v.is(Tag::String)) {
        auto result = parseBigIntString(*v.stringCell());
        if (!result)
            error("SyntaxError", "invalid BigInt string");
        return big(std::move(*result));
    }
    error("TypeError", "cannot convert to BigInt");
}

Value Machine::stepBigInt(Value value, bool decrement) {
    const int64_t delta = decrement ? -1 : 1;
    if (auto word = storedWord(value); word && *word != (decrement ? INT64_MIN : INT64_MAX))
        return bigWord(*word + delta);
    BigInt scratch;
    return big(value.big().get(scratch).add(BigInt::fromSigned(delta)));
}

std::optional<Value> Machine::bigIntWidthNumber(Value outer, Value inner, Value width, Value input) {
    if (!width.is(Tag::Number) || !input.is(Tag::BigInt) ||
        !outer.is(Tag::Object) || outer.object()->flavor != Flavor::Native ||
        outer.object()->functionIndex() != int(Native::Number) ||
        !inner.is(Tag::Object) || inner.object()->flavor != Flavor::Native)
        return {};
    const auto method = Native(inner.object()->functionIndex());
    if (method != Native::BigIntAsIntN && method != Native::BigIntAsUintN)
        return {};
    const double bits = width.asNumber();
    if (!(bits > -1 && bits < 65))
        return {};
    const unsigned count = unsigned(std::trunc(bits));
    const bool sign = method == Native::BigIntAsIntN || (program.quickJSCompatibility && count == 64);
    return Value::constant(narrowBigIntWord(input.big().low64(), count, sign));
}

Value Machine::bigIntAsN(Native method, Value size, Value input) {
    const auto width = toIndex(size);
    const auto value = toBigInt(input);
    const auto number = value.big();
    // QuickJS keeps the sign of a complete 64-bit word. With a partial
    // high word it also preserves negatives that already fit entirely
    // within the lower complete words. Standard mode uses unsigned modulo.
    const bool compat = program.quickJSCompatibility && width >= 64;
    const bool signedResult = method == Native::BigIntAsIntN || (compat && width % 64 == 0);
    if (signedResult ? number.fitsSignedBits(width) : !number.negative() && number.bits() <= width)
        return value;
    if (compat && !signedResult && number.negative() && number.fitsSignedBits(width - width % 64))
        return value;
    if (width > std::numeric_limits<int32_t>::max())
        error("RangeError", "BigInt result is too large");
    if ((value.isInlineBigInt() || value.isWordBigInt()) && width <= 64) {
        if (!width)
            return Value::inlineBigInt(0);
        const uint64_t mask = UINT64_MAX >> (64 - width);
        const uint64_t residue = number.low64() & mask;
        if (signedResult && (residue >> (width - 1)))
            return bigWord(std::bit_cast<int64_t>(residue | ~mask));
        if (residue <= INT64_MAX)
            return bigWord(int64_t(residue));
        return big(BigInt(residue));
    }
    BigInt scratch;
    const auto &integer = number.get(scratch);
    if (width <= 64) {
        auto format = unsigned(width) * 2 + signedResult;
        auto identity = value.bigIntRepresentation();
        auto key = size_t(identity >> 4) ^ (format * 33u);
        auto &entry = bigintWidths[key];
        if (entry.input != identity || entry.format != format)
            entry = {identity, format, big(integer.truncate(size_t(width), signedResult))};
        return entry.result;
    }
    return big(integer.truncate(size_t(width), signedResult));
}

Value Machine::bigBinary(Operator op, Value a, Value b) {
    bool compare = op == Operator::Eq || op == Operator::Lt || op == Operator::Le ||
                   op == Operator::Gt || op == Operator::Ge;
    if (compare) {
        bool reverse = !a.is(Tag::BigInt);
        const auto &x = (reverse ? b : a).big();
        Value other = reverse ? a : b;
        int cmp = 0;
        switch (other.tag()) {
        case Tag::BigInt:
            cmp = x.compare(other.big());
            break;
        case Tag::String: {
            auto y = parseBigIntString(*other.stringCell());
            if (!y)
                return Value::boolean(false);
            cmp = x.compare(*y);
            break;
        }
        default: {
            double y = number(other);
            if (std::isnan(y))
                return Value::boolean(false);
            if (std::isinf(y))
                cmp = y < 0 ? 1 : -1;
            else {
                cmp = x.compare(BigInt::fromInteger(std::trunc(y)));
                if (!cmp && std::trunc(y) != y)
                    cmp = y < 0 ? 1 : -1;
            }
            break;
        }
        }
        if (reverse)
            cmp = -cmp;
        return Value::boolean(op == Operator::Eq   ? cmp == 0
                              : op == Operator::Lt ? cmp < 0
                              : op == Operator::Le ? cmp <= 0
                              : op == Operator::Gt ? cmp > 0
                                                   : cmp >= 0);
    }
    if (!a.is(Tag::BigInt) || !b.is(Tag::BigInt))
        error("TypeError", "mixed BigInt and Number operands");
    const auto leftWord = storedWord(a), rightWord = storedWord(b);
    if (leftWord && rightWord) {
        const int64_t x = *leftWord, y = *rightWord;
        switch (op) {
        case Operator::Plus:
            if (y < 0 ? x >= INT64_MIN - y : x <= INT64_MAX - y)
                return bigWord(x + y);
            break;
        case Operator::Minus:
            if (y < 0 ? x <= INT64_MAX + y : x >= INT64_MIN + y)
                return bigWord(x - y);
            break;
        case Operator::Times: {
#if defined(__GNUC__) || defined(__clang__)
            int64_t result;
            if (!__builtin_mul_overflow(x, y, &result))
                return bigWord(result);
#else
            const uint64_t left = x < 0 ? -uint64_t(x) : uint64_t(x);
            const uint64_t right = y < 0 ? -uint64_t(y) : uint64_t(y);
            const uint64_t limit = uint64_t(INT64_MAX) + ((x < 0) != (y < 0));
            if (!right || left <= limit / right)
                return bigWord(x * y);
#endif
            break;
        }
        case Operator::And: return bigWord(x & y);
        case Operator::Or: return bigWord(x | y);
        case Operator::Xor: return bigWord(x ^ y);
        case Operator::Divide:
        case Operator::Mod:
            if (!y)
                error("RangeError", "BigInt division by zero");
            if (x == INT64_MIN && y == -1)
                return op == Operator::Mod ? Value::inlineBigInt(0) : big(BigInt(UINT64_C(1) << 63));
            return bigWord(op == Operator::Divide ? x / y : x % y);
        default: break;
        }
    }
    if (op == Operator::And) {
        // A nonnegative word bounds the result even when the other operand
        // has infinitely extended sign bits.
        if (leftWord && *leftWord >= 0)
            return bigWord(int64_t(uint64_t(*leftWord) & b.big().low64()));
        if (rightWord && *rightWord >= 0)
            return bigWord(int64_t(a.big().low64() & uint64_t(*rightWord)));
    }
    BigInt left, right;
    const auto &x = a.big().get(left);
    const auto &y = b.big().get(right);
    switch (op) {
    case Operator::Plus:
        return big(x.add(y));
    case Operator::Minus:
        return big(x.subtract(y));
    case Operator::Times: {
        std::array<uint32_t, NineLimbInteger::capacity> buffer;
        if (x.digits().size() + y.digits().size() <= buffer.size()) {
            const BigIntView view(x.multiplyInto(y, buffer), x.negative() != y.negative());
            BigInt product;
            return big(view.get(product));
        }
        return big(x.multiply(y));
    }
    case Operator::Divide:
    case Operator::Mod: {
        if (y.zero())
            error("RangeError", "BigInt division by zero");
        auto [q, r] = x.divide(y, op == Operator::Divide ? BigInt::Division::Quotient : BigInt::Division::Remainder);
        return big(op == Operator::Divide ? std::move(q) : std::move(r));
    }
    case Operator::And:
    case Operator::Or:
    case Operator::Xor:
        return big(x.bitwise(y, op == Operator::And ? '&' : op == Operator::Or ? '|' : '^'));
    case Operator::Shl:
    case Operator::Shr: {
        bool left = (op == Operator::Shl) != y.negative();
        if (x.zero())
            return a;
        if (y.bits() > 30) {
            if (left)
                error("RangeError", "BigInt too large");
            return big(x.negative() ? BigInt(1).minus() : BigInt());
        }
        auto count = unsigned(std::abs(y.toDouble()));
        if (!count)
            return a;
        if (left && count > 16777216)
            error("RangeError", "BigInt too large");
        return big(x.shift(count, left));
    }
    case Operator::Power: {
        if (y.negative())
            error("RangeError", "negative BigInt exponent");
        if (y.zero())
            return big(BigInt(1));
        if (x.zero())
            return a;
        if (x.bits() == 1) {
            if (!x.negative() || y.bitwise(BigInt(1), '&').zero())
                return big(BigInt(1));
            return a;
        }
        if (y.bits() > 24 || (x.bits() - 1) * y.toDouble() > 16777216)
            error("RangeError", "BigInt too large");
        auto count = unsigned(y.toDouble());
        auto base = x;
        BigInt r(1);
        while (count) {
            if (count & 1)
                r = r.multiply(base);
            count >>= 1;
            if (count)
                base = base.multiply(base);
        }
        return big(std::move(r));
    }
    default:
        error("TypeError", "invalid BigInt operation");
    }
}
} // namespace rockjs
