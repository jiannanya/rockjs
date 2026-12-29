#include "runtime/bigint.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <vector>
namespace rockjs {
namespace {
constexpr std::string_view radixDigits = "0123456789abcdefghijklmnopqrstuvwxyz";

unsigned readDigit(unsigned char ch) {
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    const unsigned letter = ch | 32;
    return letter >= 'a' && letter <= 'z' ? letter - 'a' + 10 : 36;
}

template <unsigned Width> constexpr auto digitsByByte = [] {
    constexpr unsigned perByte = 8 / Width;
    constexpr unsigned mask = (1u << Width) - 1;
    std::array<std::array<char, perByte>, 256> table{};
    for (unsigned byte = 0; byte < table.size(); ++byte)
        for (unsigned i = 0; i < perByte; ++i)
            table[byte][perByte - 1 - i] = radixDigits[(byte >> (i * Width)) & mask];
    return table;
}();

template <unsigned Width> void writeByteDigits(char *end, size_t digits, std::span<const uint32_t> words) {
    constexpr unsigned perByte = 8 / Width;
    const size_t fullBytes = digits / perByte;
    auto byteAt = [words](size_t index) { return (words[index / 4] >> (8 * (index % 4))) & 255U; };
    for (size_t index = 0; index < fullBytes; ++index) {
        end -= perByte;
        std::memcpy(end, digitsByByte<Width>[byteAt(index)].data(), perByte);
    }
    const size_t partial = digits % perByte;
    if (partial)
        std::memcpy(end - partial, digitsByByte<Width>[byteAt(fullBytes)].data() + perByte - partial, partial);
}
} // namespace

BigInt::BigInt(uint64_t v) {
    if (v)
        words.push_back(uint32_t(v));
    if (v >> 32)
        words.push_back(uint32_t(v >> 32));
}
BigInt BigInt::fromSigned(int64_t value) {
    BigInt result(value < 0 ? uint64_t(0) - uint64_t(value) : uint64_t(value));
    result.neg = value < 0;
    return result;
}
BigInt BigInt::fromLimbs(std::span<const uint32_t> magnitude, bool negative) {
    BigInt result;
    result.words.resizeForOverwrite(magnitude.size());
    std::copy(magnitude.begin(), magnitude.end(), result.words.begin());
    result.neg = negative;
    result.normalize();
    return result;
}
std::optional<int64_t> BigInt::asInt64() const {
    if (words.empty())
        return 0;
    if (words.size() > 2)
        return {};
    const auto magnitude = uint64_t(words[0]) | (words.size() == 2 ? uint64_t(words[1]) << 32 : 0);
    if (magnitude > uint64_t(INT64_MAX) + unsigned(neg))
        return {};
    return std::bit_cast<int64_t>(neg ? -magnitude : magnitude);
}
std::string BigIntView::format(int radix) const {
    if (limbs) {
        BigInt temporary;
        return get(temporary).format(radix);
    }
    if (radix < 2 || radix > 36)
        throw std::invalid_argument("invalid radix");
    char buffer[65];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), wordOrCount, radix);
    return {buffer, result.ptr};
}
int BigIntView::compare(BigIntView other) const {
    if (limbs && other.limbs) {
        BigInt left, right;
        return get(left).compare(other.get(right));
    }
    const auto left = asInt64();
    const auto right = other.asInt64();
    if (!left)
        return negative() ? -1 : 1;
    if (!right)
        return other.negative() ? 1 : -1;
    return int(*left > *right) - int(*left < *right);
}
uint32_t BigIntView::shiftedWord(unsigned offset) const {
    if (!limbs)
        return offset < 64 ? uint32_t(wordOrCount >> offset) : negative() ? UINT32_MAX : 0U;
    const size_t first = offset / 32;
    if (first >= count())
        return negative() ? UINT32_MAX : 0U;
    const unsigned advance = offset % 32;
    auto result = limbs[first] >> advance;
    if (advance && first + 1 < count())
        result |= limbs[first + 1] << (32 - advance);
    if (!negative())
        return result;
    // Arithmetic right shift rounds negative values toward negative infinity.
    const auto lowerMask = (UINT32_C(1) << advance) - 1;
    const bool discarded = (limbs[first] & lowerMask) ||
                           std::any_of(limbs, limbs + first, [](uint32_t word) { return word != 0; });
    return 0U - result - unsigned(discarded);
}
void BigInt::normalize() {
    while (!words.empty() && !words.back())
        words.pop_back();
    if (zero())
        neg = false;
}
size_t BigInt::bits() const {
    return zero() ? 0 : 32 * (words.size() - 1) + 32 - std::countl_zero(words.back());
}
BigInt BigInt::truncate(size_t width, bool signedResult) const {
    if (!width)
        return {};
    if (width <= 64) {
        const uint64_t mask = UINT64_MAX >> (64 - width);
        auto residue = low64() & mask;
        bool negative = signedResult && ((residue >> (width - 1)) & 1);
        BigInt result(negative ? -residue & mask : residue);
        result.neg = negative;
        return result;
    }
    const auto count = 1 + (width - 1) / 32;
    const unsigned signBit = unsigned((width - 1) % 32);
    const uint32_t mask = UINT32_MAX >> (31 - signBit);
    BigInt result;
    result.words.resize(count);
    std::copy_n(words.begin(), std::min(count, words.size()), result.words.begin());
    auto complement = [&] {
        uint32_t carry = 1;
        for (auto &word : result.words) {
            word = ~word + carry;
            carry = carry && !word;
        }
    };
    if (neg)
        complement();
    result.words.back() &= mask;
    if (signedResult && ((result.words.back() >> signBit) & 1)) {
        complement();
        result.words.back() &= mask;
        result.neg = true;
    }
    result.normalize();
    return result;
}
void BigInt::appendRadixDigit(uint32_t radix, uint32_t value) {
    uint64_t c = value;
    for (auto &w : words) {
        c += uint64_t(w) * radix;
        w = uint32_t(c);
        c >>= 32;
    }
    if (c)
        words.push_back(uint32_t(c));
}
std::optional<BigInt> BigInt::parse(std::string_view s) {
    auto ws = [](char c) { return c == ' ' || (c >= 9 && c <= 13); };
    while (!s.empty() && ws(s.front()))
        s.remove_prefix(1);
    while (!s.empty() && ws(s.back()))
        s.remove_suffix(1);
    if (s.empty())
        return BigInt{};
    bool sign = s.front() == '-' || s.front() == '+';
    bool negative = s.front() == '-';
    if (sign)
        s.remove_prefix(1);
    uint32_t radix = 10;
    if (!sign && s.size() >= 2 && s[0] == '0') {
        switch (s[1] | 32) {
        case 'x':
            radix = 16;
            break;
        case 'b':
            radix = 2;
            break;
        case 'o':
            radix = 8;
            break;
        }
        if (radix != 10)
            s.remove_prefix(2);
    }
    if (s.empty())
        return {};
    BigInt r;
    if (radix == 10) {
#if defined(__SIZEOF_INT128__)
        if (s.size() >= 72)
            return parseLongDecimal(s, negative);
#endif
        // Nine decimal digits fit in one limb. The first group can be shorter.
        constexpr size_t groupSize = 9;
        size_t width = 1 + (s.size() - 1) % groupSize;
        do {
            uint32_t group = 0;
            for (unsigned char ch : s.substr(0, width)) {
                const unsigned digit = unsigned(ch) - '0';
                if (digit > 9)
                    return {};
                group = group * 10 + digit;
            }
            r.appendRadixDigit(1000000000, group);
            s.remove_prefix(width);
            width = groupSize;
        } while (!s.empty());
    } else {
        const size_t significant = s.find_first_not_of('0');
        if (significant == s.npos)
            return r;
        s.remove_prefix(significant);
        auto pack = [&]<unsigned Base>() {
            constexpr auto width = std::countr_zero(Base);
            if (s.size() > SIZE_MAX / width)
                throw std::length_error("BigInt magnitude too large");
            r.words.reserve(1 + (s.size() * width - 1) / 32);
            uint64_t pending = 0;
            unsigned used = 0;
            for (size_t i = s.size(); i-- > 0;) {
                const unsigned digit = Base == 16 ? readDigit(s[i]) : unsigned(static_cast<unsigned char>(s[i])) - '0';
                if (digit >= Base)
                    return false;
                pending |= uint64_t(digit) << used;
                used += width;
                if (used >= 32) {
                    r.words.push_back(uint32_t(pending));
                    pending >>= 32;
                    used -= 32;
                }
            }
            if (pending)
                r.words.push_back(uint32_t(pending));
            return true;
        };
        const bool valid = radix == 2 ? pack.operator()<2>() : radix == 8 ? pack.operator()<8>() : pack.operator()<16>();
        if (!valid)
            return {};
    }
    r.neg = negative && !r.zero();
    return r;
}
uint32_t BigInt::divSmall(uint32_t n) {
    uint64_t rem = 0;
    for (size_t i = words.size(); i-- > 0;) {
        auto value = (rem << 32) | words[i];
        words[i] = uint32_t(value / n);
        rem = value % n;
    }
    normalize();
    return uint32_t(rem);
}
std::string BigInt::format(int radix) const {
    if (radix < 2 || radix > 36)
        throw std::invalid_argument("invalid radix");
    if (zero())
        return "0";
    if (words.size() <= 2 && radix == 10) {
        uint64_t n = words[0];
        if (words.size() == 2)
            n |= uint64_t(words[1]) << 32;
        return (neg ? "-" : "") + std::to_string(n);
    }
    if (std::has_single_bit(unsigned(radix))) {
        const auto width = std::countr_zero(unsigned(radix));
        const auto count = 1 + (bits() - 1) / width;
        const auto mask = unsigned(radix - 1);
        std::string result(count + neg, '\0');
        if (neg)
            result[0] = '-';
        auto *end = result.data() + result.size();
        switch (radix) {
        case 2:
            writeByteDigits<1>(end, count, digits());
            return result;
        case 4:
            writeByteDigits<2>(end, count, digits());
            return result;
        case 16:
            writeByteDigits<4>(end, count, digits());
            return result;
        default:
            break;
        }
        for (size_t digit = 0; digit < count; ++digit) {
            const size_t position = digit * width;
            const size_t limb = position / 32;
            const auto offset = unsigned(position % 32);
            uint32_t value = words[limb] >> offset;
            if (offset + width > 32 && limb + 1 < words.size())
                value |= words[limb + 1] << (32 - offset);
            result[result.size() - 1 - digit] = radixDigits[value & mask];
        }
        return result;
    }
#if defined(__SIZEOF_INT128__)
    if (radix == 10 && words.size() >= 8)
        return formatLongDecimal();
#endif
    BigInt current = *this;
    if (radix == 10) {
        std::vector<uint32_t> chunks;
        while (!current.zero())
            chunks.push_back(current.divSmall(1000000000));
        std::string out = neg ? "-" : "";
        out += std::to_string(chunks.back());
        for (size_t i = chunks.size() - 1; i-- > 0;) {
            auto part = std::to_string(chunks[i]);
            out.append(9 - part.size(), '0');
            out += part;
        }
        return out;
    }
    std::string s;
    while (!current.zero()) {
        unsigned d = current.divSmall(radix);
        s += radixDigits[d];
    }
    if (neg)
        s += '-';
    std::reverse(s.begin(), s.end());
    return s;
}
int BigInt::magnitude(const BigInt &a, const BigInt &b) {
    if (a.words.size() != b.words.size())
        return a.words.size() < b.words.size() ? -1 : 1;
    for (size_t i = a.words.size(); i-- > 0;)
        if (a.words[i] != b.words[i])
            return a.words[i] < b.words[i] ? -1 : 1;
    return 0;
}
int BigInt::compare(const BigInt &b) const {
    if (neg != b.neg)
        return neg ? -1 : 1;
    return magnitude(*this, b) * (neg ? -1 : 1);
}
BigInt BigInt::minus() const {
    BigInt r = *this;
    if (!zero())
        r.neg = !neg;
    return r;
}
BigInt BigInt::add(const BigInt &b) const {
    return combine(b, b.neg);
}

BigInt BigInt::subtract(const BigInt &b) const {
    return combine(b, !b.neg);
}

BigInt BigInt::combine(const BigInt &other, bool otherNegative) const {
    if (other.zero())
        return *this;
    const bool sameSign = neg == otherNegative;
    const bool useOther = sameSign ? words.size() < other.words.size() : magnitude(*this, other) < 0;
    BigInt result = useOther ? other : *this;
    const auto smaller = useOther ? digits() : other.digits();
    result.neg = useOther ? otherNegative : neg;

    size_t i = 0;
    if (sameSign) {
        uint64_t carry = 0;
        for (; i < smaller.size(); ++i) {
            carry += uint64_t(result.words[i]) + smaller[i];
            result.words[i] = uint32_t(carry);
            carry >>= 32;
        }
        while (carry && i < result.words.size()) {
            carry = ++result.words[i++] == 0;
        }
        if (carry)
            result.words.push_back(1);
    } else {
        uint64_t borrow = 0;
        for (; i < smaller.size(); ++i) {
            const uint64_t upper = result.words[i];
            const auto lower = smaller[i] + borrow;
            result.words[i] = uint32_t(upper - lower);
            borrow = upper < lower;
        }
        while (borrow) {
            assert(i < result.words.size());
            borrow = result.words[i++]-- == 0;
        }
        result.normalize();
    }
    return result;
}
BigInt BigInt::addWord(uint32_t word) const {
    if (neg)
        return add(BigInt(word));
    BigInt result = *this;
    uint64_t carry = word;
    for (auto &limb : result.words) {
        if (!carry)
            return result;
        carry += limb;
        limb = uint32_t(carry);
        carry >>= 32;
    }
    if (carry)
        result.words.push_back(uint32_t(carry));
    return result;
}
void BigInt::increment() {
    size_t changed = 0;
    if (neg) {
        while (words[changed] == 0)
            ++changed;
        --words[changed];
        std::fill_n(words.begin(), changed, UINT32_MAX);
        normalize();
        return;
    }
    while (changed < words.size() && words[changed] == UINT32_MAX)
        ++changed;
    if (changed == words.size())
        words.push_back(1);
    else
        ++words[changed];
    std::fill_n(words.begin(), changed, uint32_t(0));
}
BigInt BigInt::shift(unsigned count, bool left) const {
    if (zero() || !count)
        return *this;
    size_t whole = count / 32;
    unsigned n = count % 32;
    BigInt r;
    r.neg = neg;
    if (left) {
        r.words.resizeForOverwrite(whole + words.size() + (n != 0));
        std::fill_n(r.words.begin(), whole, uint32_t(0));
        if (!n) {
            std::copy(words.begin(), words.end(), r.words.begin() + whole);
            return r;
        }
        uint64_t carry = 0;
        for (size_t i = 0; i < words.size(); i++) {
            uint64_t val = (uint64_t(words[i]) << n) | carry;
            r.words[whole + i] = uint32_t(val);
            carry = val >> 32;
        }
        r.words.back() = uint32_t(carry);
    } else {
        if (whole >= words.size())
            return neg ? fromSigned(-1) : BigInt();
        r.words.resizeForOverwrite(words.size() - whole);
        if (!n) {
            std::copy(words.begin() + whole, words.end(), r.words.begin());
        } else {
            for (size_t i = whole; i + 1 < words.size(); ++i) {
                r.words[i - whole] = words[i] >> n | words[i + 1] << (32 - n);
            }
            r.words.back() = words.back() >> n;
        }
        if (neg && ((words[whole] & ((UINT32_C(1) << n) - 1)) != 0 ||
                    std::any_of(words.begin(), words.begin() + whole, [](uint32_t word) { return word != 0; }))) {
            r.neg = false;
            r.increment();
            r.neg = true;
        }
    }
    r.normalize();
    return r;
}
BigInt BigInt::bitwise(const BigInt &b, char op) const {
    size_t len;
    const bool unsignedMask = op == '&' && (!neg || !b.neg);
    if (unsignedMask) {
        // A finite mask has no set bits beyond its highest limb.
        len = neg ? b.words.size() : b.neg ? words.size() : std::min(words.size(), b.words.size());
    } else {
        len = std::max(words.size(), b.words.size()) + 1;
    }
    BigInt r;
    r.words.resizeForOverwrite(len);
    uint64_t ca = neg, cb = b.neg;
    auto word = [](const BigInt &v, size_t i, uint64_t &carry) {
        uint32_t w = i < v.words.size() ? v.words[i] : 0;
        if (!v.neg)
            return w;
        uint64_t x = uint64_t(~w) + carry;
        carry = x >> 32;
        return uint32_t(x);
    };
    for (size_t i = 0; i < len; i++) {
        auto a = word(*this, i, ca), y = word(b, i, cb);
        r.words[i] = op == '&' ? a & y : op == '|' ? a | y : a ^ y;
    }
    if (!unsignedMask && r.words.back() >> 31) {
        r.neg = true;
        uint64_t c = 1;
        for (auto &w : r.words) {
            uint64_t x = uint64_t(~w) + c;
            w = uint32_t(x);
            c = x >> 32;
        }
    }
    r.normalize();
    return r;
}
std::pair<BigInt, BigInt> BigInt::divide(const BigInt &b, Division requested) const {
    if (b.zero())
        throw std::domain_error("division by zero");
    const bool wantQuotient = requested != Division::Remainder;
    const bool wantRemainder = requested != Division::Quotient;
    if (b.words.size() == 1) {
        const uint64_t divisor = b.words[0];
        uint64_t remainder = 0;
        BigInt result;
        if (wantQuotient) {
            result.words.resizeForOverwrite(words.size());
            for (size_t i = words.size(); i-- > 0;) {
                const auto window = words[i] + (remainder << 32);
                result.words[i] = uint32_t(window / divisor);
                remainder = window % divisor;
            }
            result.neg = neg != b.neg;
            result.normalize();
        } else {
            for (size_t i = words.size(); i-- > 0;)
                remainder = (words[i] + (remainder << 32)) % divisor;
        }
        return {std::move(result), wantRemainder ? fromSigned(neg ? -int64_t(remainder) : int64_t(remainder)) : BigInt()};
    }
    if (magnitude(*this, b) < 0)
        return {BigInt{}, wantRemainder ? *this : BigInt()};

#if defined(__SIZEOF_INT128__)
    if (words.size() <= 4 && b.words.size() == 2) {
        const uint64_t divisor = b.words[0] | uint64_t(b.words[1]) << 32;
        __uint128_t dividend = 0;
        for (size_t i = words.size(); i-- > 0;)
            dividend = (dividend << 32) | words[i];
        auto divided = dividend / divisor;
        BigInt quotient, remainder;
        if (wantRemainder) {
            remainder = BigInt(uint64_t(dividend - divided * divisor));
            remainder.neg = neg && !remainder.zero();
        }
        if (wantQuotient) {
            do {
                quotient.words.push_back(uint32_t(divided));
                divided >>= 32;
            } while (divided);
            quotient.neg = neg != b.neg;
        }
        return {std::move(quotient), std::move(remainder)};
    }
#endif

    // Normalize the high divisor limb for base-2^32 quotient estimates.
    constexpr uint64_t radix = UINT64_C(1) << 32;
    const auto divisorSize = b.words.size();
    const auto difference = words.size() - divisorSize;
    const unsigned shift = std::countl_zero(b.words.back());
    auto normalizeLimbs = [shift](const BigIntWords &input, BigIntWords &output) {
        uint64_t carry = 0;
        for (size_t i = 0; i < input.size(); ++i) {
            const auto digit = (uint64_t(input[i]) << shift) | carry;
            output[i] = uint32_t(digit);
            carry = digit >> 32;
        }
        return uint32_t(carry);
    };
    BigIntWords dividend, divisor;
    dividend.resizeForOverwrite(words.size() + 1);
    divisor.resizeForOverwrite(divisorSize);
    dividend.back() = normalizeLimbs(words, dividend);
    normalizeLimbs(b.words, divisor);
    const uint64_t top = divisor.back();
    const uint64_t next = divisor[divisorSize - 2];
    BigInt quotient, remainder;
    if (wantQuotient)
        quotient.words.resizeForOverwrite(difference + 1);
    for (size_t position = difference + 1; position-- > 0;) {
        const auto high = dividend[position + divisorSize];
        const auto middle = dividend[position + divisorSize - 1];
        const uint64_t numerator = (uint64_t(high) << 32) | middle;
        uint64_t estimate = high == top ? UINT32_MAX : numerator / top;
        uint64_t residual = high == top ? middle + top : numerator % top;
        const uint64_t low = dividend[position + divisorSize - 2];
        while (residual < radix && estimate * next > (residual << 32) + low) {
            --estimate;
            residual += top;
        }
        // Subtract the estimated product from the current dividend window.
        uint64_t borrow = 0;
        for (size_t i = 0; i < divisorSize; ++i) {
            auto &digit = dividend[position + i];
            const auto product = estimate * divisor[i] + borrow;
            borrow = (product >> 32) + (digit < uint32_t(product));
            digit -= uint32_t(product);
        }
        auto &highDigit = dividend[position + divisorSize];
        const bool addBack = highDigit < borrow;
        highDigit -= uint32_t(borrow);
        if (addBack) {
            --estimate;
            uint64_t carry = 0;
            for (size_t i = 0; i < divisorSize; ++i) {
                auto &digit = dividend[position + i];
                const auto sum = uint64_t(digit) + divisor[i] + carry;
                digit = uint32_t(sum);
                carry = sum >> 32;
            }
            highDigit += uint32_t(carry);
        }
        if (wantQuotient)
            quotient.words[position] = uint32_t(estimate);
    }

    if (wantQuotient) {
        quotient.neg = neg != b.neg;
        quotient.normalize();
    }
    if (wantRemainder) {
        remainder.words.resizeForOverwrite(divisorSize);
        for (size_t i = 0; i < divisorSize; ++i) {
            uint64_t window = dividend[i];
            if (shift && i + 1 < divisorSize)
                window |= uint64_t(dividend[i + 1]) << 32;
            remainder.words[i] = uint32_t(window >> shift);
        }
        remainder.neg = neg;
        remainder.normalize();
    }
    return {std::move(quotient), std::move(remainder)};
}
BigInt BigInt::fromInteger(double x) {
    if (std::abs(x) < 0x1p64) {
        BigInt value(uint64_t(std::abs(x)));
        value.neg = x < 0 && !value.zero();
        return value;
    }
    int e;
    double mantissa = std::frexp(std::abs(x), &e);
    BigInt n(uint64_t(std::ldexp(mantissa, 53)));
    n = n.shift(unsigned(std::abs(e - 53)), e >= 53);
    if (x < 0)
        n = n.minus();
    return n;
}
double BigInt::toDouble() const {
    if (zero())
        return 0;
    auto length = bits();
    if (length > 1024)
        return neg ? -INFINITY : INFINITY;
    size_t shift = length > 53 ? length - 53 : 0;
    size_t start = shift / 32;
    unsigned offset = unsigned(shift % 32);
    uint64_t top = words[start] >> offset;
    if (start + 1 < words.size())
        top |= uint64_t(words[start + 1]) << (32 - offset);
    if (offset && start + 2 < words.size())
        top |= uint64_t(words[start + 2]) << (64 - offset);
    if (shift) {
        size_t roundWord = (shift - 1) / 32;
        uint32_t roundBit = uint32_t(1) << ((shift - 1) % 32);
        if ((words[roundWord] & roundBit) &&
            ((top & 1) || (words[roundWord] & (roundBit - 1)) ||
             std::any_of(words.begin(), words.begin() + roundWord, [](uint32_t word) { return word != 0; })))
            ++top;
    }
    double n = shift ? std::ldexp(double(top), int(shift)) : double(top);
    return neg ? -n : n;
}
} // namespace rockjs
