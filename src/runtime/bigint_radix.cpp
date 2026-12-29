#include "runtime/bigint.hpp"

#if defined(__SIZEOF_INT128__)
#include <bit>
#include <charconv>
#include <vector>

namespace rockjs {
namespace {
constexpr size_t decimalDigits = 19;
constexpr uint64_t decimalRadix = UINT64_C(10000000000000000000);
constexpr auto decimalReciprocal = uint64_t(~__uint128_t(0) / decimalRadix);

uint64_t divideDecimalWord(uint64_t &word, uint64_t high) {
    // The reciprocal has an implicit high bit. Its product with the two-limb
    // input underestimates the quotient by at most one after shifting by 128 bits.
    const auto lowProduct = __uint128_t(word) * decimalReciprocal;
    const auto highProduct = __uint128_t(high) * decimalReciprocal;
    const auto middle = __uint128_t(word) + uint64_t(highProduct) + uint64_t(lowProduct >> 64);
    uint64_t quotient = high + uint64_t(highProduct >> 64) + uint64_t(middle >> 64);
    auto remainder = ((__uint128_t(high) << 64) | word) - __uint128_t(quotient) * decimalRadix;
    if (remainder >= decimalRadix) {
        ++quotient;
        remainder -= decimalRadix;
    }
    word = quotient;
    return uint64_t(remainder);
}
} // namespace

std::optional<BigInt> BigInt::parseLongDecimal(std::string_view source, bool negative) {
    auto first = source.find_first_not_of('0');
    if (first == source.npos)
        return BigInt();
    source.remove_prefix(first);
    std::vector<uint64_t> packed;
    packed.reserve(1 + (source.size() - 1) / decimalDigits);
    size_t width = 1 + (source.size() - 1) % decimalDigits;
    do {
        uint64_t group = 0;
        for (unsigned char ch : source.substr(0, width)) {
            const auto digit = unsigned(ch) - '0';
            if (digit > 9)
                return {};
            group = group * 10 + digit;
        }
        auto carry = __uint128_t(group);
        for (auto &limb : packed) {
            carry += __uint128_t(limb) * decimalRadix;
            limb = uint64_t(carry);
            carry >>= 64;
        }
        if (carry)
            packed.push_back(uint64_t(carry));
        source.remove_prefix(width);
        width = decimalDigits;
    } while (!source.empty());

    BigInt result;
    const auto count = packed.size() * 2 - (packed.back() <= UINT32_MAX);
    result.words.resizeForOverwrite(count);
    splitBigIntLimbs({result.words.begin(), count}, packed);
    result.neg = negative;
    return result;
}

std::string BigInt::formatLongDecimal() const {
    const auto count = (words.size() + 1) / 2;
    std::vector<uint64_t> packed(count);
    joinBigIntLimbs(packed, digits());
    std::vector<uint64_t> chunks;
    chunks.reserve(1 + (bits() - 1) / 63);
    for (size_t live = packed.size(); live;) {
        uint64_t remainder = 0;
        for (size_t i = live; i-- > 0;)
            remainder = divideDecimalWord(packed[i], remainder);
        if (!packed[live - 1])
            --live;
        chunks.push_back(remainder);
    }
    std::string result;
    result.reserve(chunks.size() * decimalDigits + neg);
    if (neg)
        result.push_back('-');
    char buffer[decimalDigits];
    for (size_t i = chunks.size(); i-- > 0;) {
        const auto end = std::to_chars(buffer, buffer + sizeof(buffer), chunks[i]).ptr;
        if (i + 1 != chunks.size())
            result.append(decimalDigits - size_t(end - buffer), '0');
        result.append(buffer, end);
    }
    return result;
}
} // namespace rockjs
#endif
