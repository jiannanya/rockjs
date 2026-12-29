#include "frontend/lexer.hpp"
#include "runtime/decimal_parse.hpp"
#include "runtime/numeric_remainder.hpp"
#include "runtime/radix_parse.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <type_traits>
namespace rockjs {
namespace {
struct Protected {
    int &depth;
    explicit Protected(int &d) : depth(d) {
        ++depth;
    }
    ~Protected() {
        --depth;
    }
};
template <class Unit> double parseNumber(std::basic_string_view<Unit> s) {
    using Unsigned = std::make_unsigned_t<Unit>;
    while (!s.empty() && jsWhitespace(Unsigned(s.front())))
        s.remove_prefix(1);
    while (!s.empty() && jsWhitespace(Unsigned(s.back())))
        s.remove_suffix(1);
    if (s.empty())
        return 0;
    if (s.size() >= 8) {
        const bool negative = s.front() == '-';
        const auto spelling = negative || s.front() == '+' ? s.substr(1) : s;
        if (std::ranges::equal(spelling, std::string_view("Infinity")))
            return negative ? -INFINITY : INFINITY;
    }
    if (s.size() > 2 && s[0] == '0') {
        int radix = s[1] == 'x' || s[1] == 'X'   ? 16
                    : s[1] == 'b' || s[1] == 'B' ? 2
                    : s[1] == 'o' || s[1] == 'O' ? 8
                                                 : 0;
        if (radix)
            return parseRadixNumber(s.substr(2), radix);
    }
    return parseDecimalNumber(s);
}
} // namespace
Value Machine::primitive(Value v, std::string_view hint) {
    if (!v.is(Tag::Object))
        return v;
    Protected guard(protectedDepth);
    auto exotic = get(v, propertyKey(toPrimitiveSymbol));
    if (!exotic.nullish()) {
        Value arg = text(hint);
        auto result = call(exotic, v, std::span<const Value>(&arg, 1));
        if (result.is(Tag::Object))
            error("TypeError", "expected a primitive result");
        return result;
    }
    for (auto name :
         {hint == "string" ? "toString" : "valueOf", hint == "string" ? "valueOf" : "toString"}) {
        auto f = get(v, name);
        if (f.is(Tag::Object) && f.object()->callable()) {
            auto result = call(f, v, {});
            if (!result.is(Tag::Object))
                return result;
        }
    }
    error("TypeError", "cannot convert object to primitive");
}
std::u16string Machine::toString(Value v) {
    if (v.is(Tag::Object))
        v = primitive(v, "string");
    switch (v.tag()) {
    case Tag::BigInt:
        return utf16(v.big().format());
    case Tag::Symbol:
        error("TypeError", "cannot convert a symbol to string");
    case Tag::String:
        return std::u16string(v.string());
    case Tag::Number:
        return utf16(numberText(v.asNumber()));
    case Tag::Boolean:
        return v.asBoolean() ? u"true" : u"false";
    case Tag::Null:
        return u"null";
    default:
        return u"undefined";
    }
}
std::string Machine::propertyKey(Value v) {
    if (v.is(Tag::Object))
        v = primitive(v, "string");
    if (v.is(Tag::Symbol)) {
        auto *symbol = static_cast<Symbol *>(v.cell());
        auto encoded =
            std::string(1, char(255)) + (symbol->privateName ? "#" : "") + std::to_string(symbol->id);
        symbolKeys.try_emplace(encoded, v);
        return encoded;
    }
    return key(v);
}
Value Machine::numeric(Value v) {
    v = primitive(v, "number");
    return v.is(Tag::BigInt) || v.is(Tag::Number) ? v : Value::number(number(v), heap);
}
std::string Machine::key(Value v) {
    if (v.is(Tag::Number))
        return numberText(v.asNumber());
    if (v.is(Tag::String)) {
        if (const auto narrow = v.stringCell()->latin1View())
            return utf8FromLatin1(*narrow);
        return utf8(v.string());
    }
    return utf8(toString(v));
}
std::string_view Machine::numberFailure(Value value) const {
    if (!program.quickJSCompatibility)
        return "cannot convert value to number";
    return value.is(Tag::BigInt) ? "cannot convert bigint to number" : "cannot convert symbol to number";
}
double Machine::number(Value v) {
    if (v.is(Tag::Object))
        v = primitive(v, "number");
    if (v.is(Tag::BigInt) || v.is(Tag::Symbol))
        error("TypeError", numberFailure(v));
    switch (v.tag()) {
    case Tag::Number:
        return v.asNumber();
    case Tag::Boolean:
        return v.asBoolean();
    case Tag::Null:
        return 0;
    case Tag::String: {
        auto *str = v.stringCell();
        auto &entry = parsedStrings[(reinterpret_cast<uintptr_t>(str) >> 4)];
        if (entry.string != str) {
            const auto latin = str->latin1View();
            entry = {str, latin ? parseNumber(*latin) : parseNumber(v.string())};
        }
        return entry.number;
    }
    default:
        return NAN;
    }
}
Value Machine::unary(Operator op, Value v) {
    switch (op) {
    case Operator::Pos:
        if (v.is(Tag::Object))
            v = primitive(v, "number");
        return v.is(Tag::Number) ? v : Value::number(number(v), heap);
    case Operator::Neg: {
        v = numeric(v);
        if (!v.is(Tag::BigInt))
            return program.quickJSCompatibility && !v.integerOperand() ? Value::floating(-v.asNumber(), heap)
                                                                       : Value::number(-v.asNumber(), heap);
        if (v.isInlineBigInt())
            return bigWord(-int64_t(v.asInlineBigInt()));
        BigInt scratch;
        return big(v.big().get(scratch).minus());
    }
    case Operator::Not:
        return Value::boolean(!truth(v));
    case Operator::Invert: {
        v = numeric(v);
        if (!v.is(Tag::BigInt))
            return Value::number(std::bit_cast<int32_t>(~uint32(number(v))));
        if (v.isInlineBigInt())
            return bigWord(-int64_t(v.asInlineBigInt()) - 1);
        BigInt scratch;
        return big(v.big().get(scratch).minus().add(BigInt::fromSigned(-1)));
    }
    case Operator::Void:
        return {};
    case Operator::Typeof:
        return typeName(v);
    default:
        error("TypeError", "invalid unary operation");
    }
}
Value Machine::numberBinary(Operator op, Value a, Value b) {
    auto result = numberBinary(op, a.asNumber(), b.asNumber());
    if (program.quickJSCompatibility && op <= Operator::Power && (!a.integerOperand() || !b.integerOperand()))
        return Value::floating(result.asNumber(), heap);
    return result;
}
Value Machine::numberBinary(Operator op, double x, double y) {
    switch (op) {
    case Operator::Plus:
        return Value::number(x + y, heap);
    case Operator::Minus:
        return Value::number(x - y, heap);
    case Operator::Times:
        return Value::number(x * y, heap);
    case Operator::Divide:
        return Value::number(x / y, heap);
    case Operator::Mod:
        return Value::number(numericRemainder(x, y), heap);
    case Operator::Power:
        return Value::number(std::isnan(y) || (std::abs(x) == 1 && std::isinf(y)) ? NAN : std::pow(x, y), heap);
    case Operator::Lt:
        return Value::boolean(x < y);
    case Operator::Le:
        return Value::boolean(x <= y);
    case Operator::Gt:
        return Value::boolean(x > y);
    case Operator::Ge:
        return Value::boolean(x >= y);
    default:
        break;
    }
    uint32_t m = uint32(x), n = uint32(y);
    switch (op) {
    case Operator::And:
        m &= n;
        break;
    case Operator::Or:
        m |= n;
        break;
    case Operator::Xor:
        m ^= n;
        break;
    case Operator::Shl:
        m <<= (n & 31);
        break;
    case Operator::Shr:
        return Value::number(std::bit_cast<int32_t>(m) >> (n & 31));
    case Operator::Ushr:
        return Value::number(m >> (n & 31));
    default:
        error("TypeError", "invalid binary operation");
    }
    return Value::number(std::bit_cast<int32_t>(m));
}
Value Machine::binary(Operator op, Value a, Value b) {
    if (op == Operator::StrictEq || op == Operator::StrictNe)
        return Value::boolean(equal(a, b) ^ (op == Operator::StrictNe));
    if (op == Operator::In) {
        if (!b.is(Tag::Object))
            error("TypeError", program.quickJSCompatibility ? "invalid 'in' operand"
                                                           : "right operand of in must be an object");
        return Value::boolean(has(b.object(), a));
    }
    if (op == Operator::Instance) {
        if (auto result = fastInstance(a, b))
            return Value::boolean(*result);
        if (!b.is(Tag::Object))
            error("TypeError", "expected object");
        auto method = get(b, instanceKey);
        if (!method.nullish())
            return Value::boolean(truth(call(method, b, std::span<const Value>(&a, 1))));
        if (!b.object()->callable())
            error("TypeError", "expected constructor");
        return Value::boolean(ordinaryInstance(a, b));
    }
    if (op == Operator::Eq || op == Operator::Ne) {
        bool result;
        if (a.tag() == b.tag())
            result = equal(a, b);
        else if (a.nullish() || b.nullish())
            result = equalsNullish(a.nullish() ? b : a);
        else if (a.is(Tag::Object) || b.is(Tag::Object)) {
            if (a.is(Tag::Object))
                a = primitive(a);
            else
                b = primitive(b);
            result = truth(binary(Operator::Eq, a, b));
        } else if (a.is(Tag::Symbol) || b.is(Tag::Symbol))
            result = false;
        else if (a.is(Tag::BigInt) || b.is(Tag::BigInt))
            result = truth(bigBinary(Operator::Eq, a, b));
        else {
            double x = number(a);
            result = x == number(b);
        }
        return Value::boolean(result ^ (op == Operator::Ne));
    }
    if (a.is(Tag::Number) && b.is(Tag::Number))
        return numberBinary(op, a, b);
    if (op != Operator::Plus && op != Operator::Lt && op != Operator::Gt && op != Operator::Le &&
        op != Operator::Ge) {
        a = numeric(a);
        b = numeric(b);
    }
    auto hint = op == Operator::Plus ? "default" : "number";
    if (a.is(Tag::Object))
        a = primitive(a, hint);
    if (b.is(Tag::Object))
        b = primitive(b, hint);
    if (op == Operator::Plus && (a.is(Tag::String) || b.is(Tag::String))) {
        if (a.is(Tag::Number))
            return concatenateNumber(b, a.asNumber(), false);
        if (b.is(Tag::Number))
            return concatenateNumber(a, b.asNumber(), true);
        if (!a.is(Tag::String))
            a = stringValue(a);
        if (!b.is(Tag::String))
            b = stringValue(b);
        return concatenate(a, b);
    }
    if (a.is(Tag::String) && b.is(Tag::String)) {
        if (op == Operator::Lt)
            return Value::boolean(a.string() < b.string());
        if (op == Operator::Le)
            return Value::boolean(a.string() <= b.string());
        if (op == Operator::Gt)
            return Value::boolean(a.string() > b.string());
        if (op == Operator::Ge)
            return Value::boolean(a.string() >= b.string());
    }
    if (a.is(Tag::BigInt) || b.is(Tag::BigInt))
        return bigBinary(op, a, b);
    if (program.quickJSCompatibility && op <= Operator::Power) {
        if (!a.is(Tag::Number))
            a = Value::number(number(a), heap);
        if (!b.is(Tag::Number))
            b = Value::number(number(b), heap);
        return numberBinary(op, a, b);
    }
    return numberBinary(op, number(a), number(b));
}
} // namespace rockjs
