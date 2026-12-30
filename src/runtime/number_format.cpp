#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
namespace rockjs {
namespace {
// Only exact halfway values can distinguish printf-style ties-to-even from JS ties-away.
// Write x as an odd integer times 2^e. A half-integer at decimal place d requires e+d=-1.
bool possibleTie(double x, int place) {
    if (x == 0)
        return false;
    uint64_t bits = std::bit_cast<uint64_t>(x);
    int biased = int((bits >> 52) & 2047);
    uint64_t mantissa = bits & ((uint64_t(1) << 52) - 1);
    if (biased)
        mantissa |= uint64_t(1) << 52;
    return (biased ? biased - 1023 - 52 : -1074) + std::countr_zero(mantissa) + place == -1;
}
std::string exponential(std::string digits, int exponent) {
    if (digits.size() > 1)
        digits.insert(1, ".");
    return digits + "e" + (exponent >= 0 ? "+" : "") + std::to_string(exponent);
}
} // namespace
std::string_view numberText(double value, NumberTextBuffer &result) {
    if (std::isnan(value))
        return "NaN";
    if (std::isinf(value))
        return value < 0 ? "-Infinity" : "Infinity";
    if (value == 0)
        return "0";
    const auto begin = result.data(), end = begin + result.size();
    if (value >= -9007199254740991. && value <= 9007199254740991. && std::trunc(value) == value)
        return {begin, std::to_chars(begin, end, int64_t(value)).ptr};

    const auto absolute = std::abs(value);
    if (absolute < 1e-6 || absolute >= 1e21) {
        auto *last = std::to_chars(begin, end, value, std::chars_format::scientific).ptr;
        if (last[-4] == 'e' && last[-2] == '0') {
            last[-2] = last[-1];
            --last;
        }
        return {begin, last};
    }
    // In this range the value has a fractional part. Each extra significant
    // digit lengthens its fixed notation, so shortest fixed gives the JS digits.
    if (absolute < 0x1p52)
        return {begin, std::to_chars(begin, end, value, std::chars_format::fixed).ptr};

    // Large integers can have several equally long round-tripping spellings.
    // Select the fewest significant digits before padding to fixed notation.
    NumberTextBuffer scientific;
    const auto digits = scientific.data();
    const auto last = std::to_chars(digits, digits + scientific.size(), absolute,
                                    std::chars_format::scientific).ptr;
    const auto marker = std::find(digits, last, 'e');
    assert(marker + 2 < last);
    int exponent = 0;
    std::from_chars(marker + 2, last, exponent);
    auto *out = begin;
    if (value < 0)
        *out++ = '-';
    const auto length = int(marker - digits);
    const auto count = length - (length > 1);
    assert(count <= exponent + 1 && exponent < 21);
    *out++ = digits[0];
    if (count > 1)
        out = std::copy(digits + 2, marker, out);
    out = std::fill_n(out, exponent + 1 - count, '0');
    return {begin, out};
}

std::string numberText(double value) {
    NumberTextBuffer buffer;
    return std::string(numberText(value, buffer));
}

Value Machine::formatNumber(Native n, Value self, std::span<const Value> args) {
    Value value = self.is(Tag::Object) ? self.object()->primitiveValue() : self;
    if (!value.is(Tag::Number))
        error("TypeError", "expected number");
    double x = value.asNumber();
    bool supplied = !args.empty() && !args[0].is(Tag::Undefined);
    bool exp = n == Native::ToExponential;
    if (!supplied && !exp)
        return text(numberText(x));
    double precision = supplied ? std::trunc(number(args[0])) : 0;
    if (std::isnan(precision))
        precision = 0;
    if (!std::isfinite(x))
        return text(numberText(x));
    if (supplied && (precision < (exp ? 0 : 1) || precision > 100))
        error("RangeError", "invalid precision");
    std::string sign = x < 0 ? "-" : "";
    x = std::abs(x);
    if (!supplied) {
        char buf[64];
        auto last = std::to_chars(buf, buf + 64, x, std::chars_format::scientific).ptr;
        std::string s(buf, last);
        size_t split = s.find('e');
        int power = std::stoi(s.substr(split + 1));
        return text(sign + s.substr(0, split) + "e" + (power >= 0 ? "+" : "") + std::to_string(power));
    }
    size_t p = size_t(precision) + (exp ? 1 : 0);
    int exponent = 0;
    std::string digits = "0";
    std::array<char, 128> buf;
    auto end =
        std::to_chars(buf.data(), buf.data() + buf.size(), x, std::chars_format::scientific, int(p) - 1)
            .ptr;
    auto marker = std::find(buf.data(), end, 'e');
    int absExponent = 0;
    std::from_chars(marker + 2, end, absExponent);
    exponent = marker[1] == '-' ? -absExponent : absExponent;
    if (!possibleTie(x, int(p) - 1 - exponent)) {
        digits.assign(1, buf[0]);
        if (p > 1)
            digits.append(buf.data() + 2, marker);
    } else {
        if (x != 0) {
            int shift;
            double frac = std::frexp(x, &shift);
            shift -= 53;
            BigInt coeff(uint64_t(std::ldexp(frac, 53)));
            if (shift >= 0)
                coeff = coeff.shift(shift, true);
            else {
                BigInt power(5);
                int k = -shift;
                while (k) {
                    if (k & 1)
                        coeff = coeff.multiply(power);
                    k >>= 1;
                    if (k)
                        power = power.multiply(power);
                }
            }
            digits = coeff.format();
            exponent = int(digits.size()) - 1 + std::min(shift, 0);
        }
        bool round = digits.size() > p && digits[p] >= '5';
        digits.resize(p, '0');
        if (round) {
            size_t i = p;
            while (i && digits[i - 1] == '9')
                digits[--i] = '0';
            if (i)
                ++digits[i - 1];
            else {
                digits[0] = '1';
                ++exponent;
            }
        }
    }
    if (exp || exponent < -6 || exponent >= int(p))
        return text(sign + exponential(digits, exponent));
    if (exponent < 0)
        return text(sign + "0." + std::string(-1 - exponent, '0') + digits);
    if (size_t(exponent + 1) < digits.size())
        digits.insert(exponent + 1, ".");
    return text(sign + digits);
}
Value Machine::formatFixed(Value self, std::span<const Value> args) {
    auto x = self.is(Tag::Object) ? self.object()->primitiveValue() : self;
    if (!x.is(Tag::Number))
        error("TypeError", "expected number");
    double precision = args.empty() ? 0 : std::trunc(number(args[0]));
    if (std::isnan(precision))
        precision = 0;
    if (precision < 0 || precision > 100)
        error("RangeError", "invalid precision");
    if (!std::isfinite(x.asNumber()) || std::abs(x.asNumber()) >= 1e21)
        return text(numberText(x.asNumber()));
    int digits = int(precision), exp = 0;
    if (!possibleTie(x.asNumber(), digits)) {
        char buffer[128];
        auto end = std::to_chars(buffer, buffer + sizeof buffer, x.asNumber() == 0 ? 0. : x.asNumber(),
                                 std::chars_format::fixed, digits)
                       .ptr;
        return copyString(std::string_view(buffer, end - buffer));
    }
    double frac = std::frexp(std::abs(x.asNumber()), &exp);
    BigInt scaled(uint64_t(std::ldexp(frac, 53)));
    for (int i = 0; i < digits; i++)
        scaled = scaled.multiply(BigInt(5));
    int shift = exp - 53 + digits;
    if (shift >= 0)
        scaled = scaled.shift(shift, true);
    else
        scaled = scaled.add(BigInt(1).shift(-shift - 1, true)).shift(-shift, false);
    auto out = scaled.format();
    if (digits > 0) {
        if (int(out.size()) <= digits)
            out.insert(0, digits + 1 - out.size(), '0');
        out.insert(out.size() - digits, ".");
    }
    return text(x.asNumber() < 0 ? "-" + out : out);
}
} // namespace rockjs
