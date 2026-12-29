#include "runtime/value.hpp"
#include <bit>
#include <charconv>
#include <cmath>

namespace rockjs {
namespace {
constexpr char digitCharacters[] = "0123456789abcdefghijklmnopqrstuvwxyz";

struct BinaryInterval {
    uint64_t significand;
    unsigned lowerDistance;
    bool checkNearest;
    int exponent;

    BinaryInterval(double value, bool quickJSCompatibility) {
        const auto bits = std::bit_cast<uint64_t>(value);
        const auto fraction = bits & ((UINT64_C(1) << 52) - 1);
        const int biasedExponent = int(bits >> 52);
        significand = fraction | (biasedExponent ? UINT64_C(1) << 52 : 0);
        exponent = biasedExponent ? biasedExponent - 1075 : -1074;
        // The gap below an exact power of two is smaller, except at the
        // normal/subnormal boundary where both neighbors have the same spacing.
        lowerDistance = biasedExponent > 1 && !fraction ? 1 : 2;
        checkNearest = quickJSCompatibility && lowerDistance == 1;
    }
};

std::string render(std::string digits, int point) {
    while (digits.size() > 1 && digits.back() == '0')
        digits.pop_back();
    if (point >= int(digits.size())) {
        digits.append(size_t(point) - digits.size(), '0');
        return digits;
    }
    if (point <= 0)
        return "0." + std::string(size_t(-point), '0') + digits;
    if (point < int(digits.size()))
        digits.insert(size_t(point), 1, '.');
    return digits;
}

std::string integerDigits(uint64_t value, unsigned radix) {
    char bytes[64];
    const auto end = std::to_chars(bytes, bytes + sizeof(bytes), value, int(radix)).ptr;
    return {bytes, end};
}

class DigitBuffer {
    std::string digits;
    unsigned radix;
    bool inclusive, odd = false;
    size_t pendingUpper = 0;

  public:
    DigitBuffer(unsigned radix, bool inclusive) : radix(radix), inclusive(inclusive) {}

    bool append(unsigned digit, int compareLower, int compareUpper, int compareHalf, bool asymmetric) {
        digits.push_back(digitCharacters[digit]);
        odd = (unsigned(odd) * radix + digit) & 1;
        const bool lower = compareLower < int(inclusive), upper = compareUpper < int(inclusive);
        if (!lower && !upper)
            return false;
        const bool nearestUp = compareHalf > 0 || (compareHalf == 0 && odd);
        // On a binary spacing boundary a shorter upper candidate can be
        // valid while the closer lower one is outside the rounding interval.
        // QuickJS stops removing digits at the first such precision. Track
        // the shortest uninterrupted run of valid nearest candidates.
        if (asymmetric && !lower) {
            if (!nearestUp)
                pendingUpper = 0;
            else if (!pendingUpper)
                pendingUpper = digits.size();
            return false;
        }
        if (pendingUpper)
            digits.resize(pendingUpper);
        if (pendingUpper || (upper && (!lower || nearestUp))) {
            size_t i = digits.size();
            while (i && digits[i - 1] == digitCharacters[radix - 1])
                digits[--i] = '0';
            if (i)
                digits[i - 1] = digits[i - 1] == '9' ? 'a' : char(digits[i - 1] + 1);
            else
                digits.insert(digits.begin(), '1');
        }
        return true;
    }

    std::string finish(int exponent, size_t emitted) {
        // A carry through all the digits places one more digit before the point.
        const int point = exponent + 1 + int(digits.size() > (pendingUpper ? pendingUpper : emitted));
        return render(std::move(digits), point);
    }
};

std::optional<std::string> wordDigits(const BinaryInterval &value, unsigned radix) {
    // Boundaries are expressed in quarters of the spacing above the value.
    uint64_t numerator = value.significand * 4, denominator = 1;
    uint64_t lower = value.lowerDistance, upper = 2;
    const int shift = value.exponent - 2;
    if (shift < 0) {
        if (shift <= -64)
            return {};
        denominator <<= -shift;
    } else {
        if (shift >= 64 || numerator > (UINT64_MAX >> shift))
            return {};
        numerator <<= shift;
        lower <<= shift;
        upper <<= shift;
    }
    if (denominator > UINT64_MAX / radix)
        return {};
    int exponent = 0;
    while (numerator < denominator) {
        numerator *= radix;
        lower *= radix;
        upper *= radix;
        --exponent;
    }
    while (denominator <= numerator / radix) {
        denominator *= radix;
        ++exponent;
    }
    if (denominator > UINT64_MAX / radix)
        return {};

    auto compare = [](uint64_t a, uint64_t b) { return int(a > b) - int(a < b); };
    DigitBuffer digits(radix, !(value.significand & 1));
    for (size_t emitted = 1;; ++emitted) {
        const auto digit = unsigned(numerator / denominator);
        const auto remainder = numerator % denominator, complement = denominator - remainder;
        if (digits.append(digit, compare(remainder, lower), compare(complement, upper), compare(remainder, complement),
                          value.checkNearest && complement > lower))
            return digits.finish(exponent, emitted);
        numerator = remainder * radix;
        lower *= radix;
        upper *= radix;
    }
}

BigInt radixPower(unsigned radix, int exponent) {
    BigInt result(1), factor(radix);
    while (exponent) {
        if (exponent & 1)
            result = result.multiply(factor);
        exponent >>= 1;
        if (exponent)
            factor = factor.multiply(factor);
    }
    return result;
}

std::string largeDigits(double number, const BinaryInterval &value, unsigned radix) {
    BigInt numerator(value.significand * 4), denominator(1);
    BigInt lower(value.lowerDistance), upper(2), base(radix);
    const int shift = value.exponent - 2;
    if (shift < 0)
        denominator = denominator.shift(-shift, true);
    else {
        numerator = numerator.shift(shift, true);
        lower = lower.shift(shift, true);
        upper = upper.shift(shift, true);
    }

    // Estimate the first digit position, then normalize the ratio exactly.
    int exponent = int(std::floor(std::log(number) / std::log(double(radix))));
    auto scale = [&](const BigInt &factor) {
        numerator = numerator.multiply(factor);
        lower = lower.multiply(factor);
        upper = upper.multiply(factor);
    };
    if (exponent < 0)
        scale(radixPower(radix, -exponent));
    else if (exponent > 0)
        denominator = denominator.multiply(radixPower(radix, exponent));
    while (numerator.compare(denominator) < 0) {
        scale(base);
        --exponent;
    }
    for (auto next = denominator.multiply(base); numerator.compare(next) >= 0; next = denominator.multiply(base)) {
        denominator = std::move(next);
        ++exponent;
    }

    DigitBuffer digits(radix, !(value.significand & 1));
    for (size_t emitted = 1;; ++emitted) {
        auto [digit, remainder] = numerator.divide(denominator);
        auto complement = denominator.add(remainder.minus());
        if (digits.append(unsigned(digit.low64()), remainder.compare(lower), complement.compare(upper),
                          remainder.compare(complement), value.checkNearest && complement.compare(lower) > 0))
            return digits.finish(exponent, emitted);
        numerator = remainder.multiply(base);
        lower = lower.multiply(base);
        upper = upper.multiply(base);
    }
}

std::string unsignedRadixText(double number, unsigned radix, bool quickJSCompatibility) {
    if (number < 0x1p53 && std::trunc(number) == number)
        return integerDigits(uint64_t(number), radix);
    const BinaryInterval value(number, quickJSCompatibility);
    if (std::has_single_bit(radix)) {
        const int bitsPerDigit = std::countr_zero(radix);
        int power = value.exponent / bitsPerDigit;
        if (value.exponent % bitsPerDigit < 0)
            --power;
        auto digits = integerDigits(value.significand << (value.exponent - power * bitsPerDigit), radix);
        const int point = int(digits.size()) + power;
        return render(std::move(digits), point);
    }
    if (auto fast = wordDigits(value, radix))
        return std::move(*fast);
    return largeDigits(number, value, radix);
}
} // namespace

std::string numberRadixText(double number, unsigned radix, bool quickJSCompatibility) {
    if (number == 0 || !std::isfinite(number))
        return numberText(number);
    auto result = unsignedRadixText(std::abs(number), radix, quickJSCompatibility);
    if (number < 0)
        result.insert(result.begin(), '-');
    return result;
}
} // namespace rockjs
