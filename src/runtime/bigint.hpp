#pragma once
#include "runtime/bigint_words.hpp"
#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
namespace rockjs {
inline double narrowBigIntWord(uint64_t input, unsigned width, bool signedResult) {
    if (!width)
        return 0;
    const uint64_t mask = UINT64_MAX >> (64 - width);
    const uint64_t residue = input & mask;
    return signedResult && (residue >> (width - 1)) ? -double(-residue & mask) : double(residue);
}

class BigInt {
    friend class BigIntView;
    BigIntWords words;
    bool neg = false;
    void normalize();
    static int magnitude(const BigInt &, const BigInt &);
    BigInt combine(const BigInt &, bool otherNegative) const;
#if defined(__SIZEOF_INT128__)
    static std::optional<BigInt> parseLongDecimal(std::string_view, bool negative);
    std::string formatLongDecimal() const;
#endif
    uint32_t divSmall(uint32_t);

  public:
    BigInt() = default;
    explicit BigInt(uint64_t);
    static BigInt fromSigned(int64_t);
    static BigInt fromLimbs(std::span<const uint32_t>, bool negative);
    static std::optional<BigInt> parse(std::string_view);
    static BigInt fromInteger(double);
    bool zero() const {
        return words.empty();
    }
    bool negative() const {
        return neg;
    }
    std::optional<int64_t> asInt64() const;
    std::optional<uint32_t> asUint32() const {
        if (neg || words.size() > 1)
            return {};
        return words.empty() ? 0U : words[0];
    }
    uint64_t low64() const {
        uint64_t value = words.empty() ? 0 : words[0];
        if (words.size() > 1)
            value |= uint64_t(words[1]) << 32;
        return neg ? uint64_t(0) - value : value;
    }
    size_t bits() const;
    size_t ownedBytes() const { return words.ownedBytes(); }
    std::span<const uint32_t> digits() const { return {words.begin(), words.size()}; }
    size_t hash() const {
        size_t h = neg;
        for (uint32_t w : words)
            h = (h ^ w) * size_t(16777619);
        return h;
    }
    double toDouble() const;
    std::string format(int radix = 10) const;
    int compare(const BigInt &) const;
    BigInt minus() const;
    BigInt add(const BigInt &) const;
    BigInt subtract(const BigInt &) const;
    BigInt addWord(uint32_t) const;
    void increment();
    // Append one nonnegative digit or a group in the given radix.
    void appendRadixDigit(uint32_t radix, uint32_t value);
    BigInt multiply(const BigInt &) const;
    std::span<const uint32_t> multiplyInto(const BigInt &, std::span<uint32_t>) const;
    BigInt shift(unsigned count, bool left) const;
    BigInt truncate(size_t width, bool signedResult) const;
    BigInt bitwise(const BigInt &, char op) const;
    enum class Division { Quotient, Remainder, Both };
    std::pair<BigInt, BigInt> divide(const BigInt &, Division = Division::Both) const;
};

// A view holds either a signed word or immutable limbs and a signed limb count.
class BigIntView {
    const uint32_t *limbs = nullptr;
    int64_t wordOrCount = 0;

    uint64_t magnitude() const {
        if (limbs)
            return uint64_t(limbs[0]) | (count() > 1 ? uint64_t(limbs[1]) << 32 : 0);
        return negative() ? -uint64_t(wordOrCount) : uint64_t(wordOrCount);
    }
    size_t count() const { return size_t(negative() ? -wordOrCount : wordOrCount); }

  public:
    explicit BigIntView(int64_t value) : wordOrCount(value) {}
    BigIntView(std::span<const uint32_t> digits, bool negative)
        : limbs(digits.empty() ? nullptr : digits.data()),
          wordOrCount(negative ? -int64_t(digits.size()) : int64_t(digits.size())) {}
    BigIntView(const BigInt &value) : BigIntView(value.digits(), value.negative()) {}

    bool zero() const { return wordOrCount == 0; }
    bool negative() const { return wordOrCount < 0; }
    size_t bits() const {
        return limbs ? (count() - 1) * 32 + std::bit_width(limbs[count() - 1]) : std::bit_width(magnitude());
    }
    bool fitsSignedBits(uint64_t width) const {
        const auto n = bits();
        if (n != width || !negative())
            return n < width || zero();
        // Only the negative power of two at the signed lower bound fits.
        if (!limbs)
            return std::has_single_bit(magnitude());
        for (size_t i = 0; i + 1 < count(); ++i)
            if (limbs[i])
                return false;
        return std::has_single_bit(limbs[count() - 1]);
    }
    std::optional<int64_t> asInt64() const {
        if (limbs && (count() > 2 || magnitude() > uint64_t(INT64_MAX) + unsigned(negative())))
            return {};
        return std::bit_cast<int64_t>(low64());
    }
    uint64_t low64() const {
        if (!limbs)
            return uint64_t(wordOrCount);
        return negative() ? -magnitude() : magnitude();
    }
    uint32_t shiftedWord(unsigned offset) const;
    double toDouble() const {
        if (!limbs)
            return double(wordOrCount);
        BigInt temporary;
        return get(temporary).toDouble();
    }
    std::optional<uint32_t> asUint32() const {
        if (negative() || (limbs ? count() > 1 : uint64_t(wordOrCount) > UINT32_MAX))
            return {};
        return limbs ? limbs[0] : uint32_t(wordOrCount);
    }
    size_t hash() const {
        if (limbs) {
            size_t hash = negative();
            for (auto limb : std::span<const uint32_t>(limbs, count()))
                hash = (hash ^ limb) * size_t(16777619);
            return hash;
        }
        auto bits = magnitude();
        auto hash = (size_t(negative()) ^ uint32_t(bits)) * size_t(16777619);
        auto high = uint32_t(bits >> 32);
        return high ? (hash ^ high) * size_t(16777619) : hash;
    }
    std::string format(int radix = 10) const;
    int compare(BigIntView) const;
    // Scratch borrows the view's read-only storage when the input has multiple limbs.
    const BigInt &get(BigInt &temporary) const {
        if (limbs) {
            temporary.words = BigIntWords::borrow({limbs, count()});
            temporary.neg = negative();
        } else {
            temporary = BigInt::fromSigned(wordOrCount);
        }
        return temporary;
    }
    BigInt copy() const {
        if (!limbs)
            return BigInt::fromSigned(wordOrCount);
        BigInt temporary;
        return get(temporary);
    }
};
} // namespace rockjs
