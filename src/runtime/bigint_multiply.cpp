#include "runtime/bigint.hpp"
#include <algorithm>
#include <array>
#include <limits>
#include <memory>

namespace rockjs {
namespace {
template <class Limb> constexpr unsigned limbBits = std::numeric_limits<Limb>::digits;
constexpr size_t minimumSplit = 32;

bool splitProduct(size_t left, size_t right) {
    const auto smaller = std::min(left, right);
    return smaller >= minimumSplit && std::max(left, right) - smaller <= smaller / 2;
}

template <class Limb> std::span<const Limb> significant(std::span<const Limb> digits) {
    while (!digits.empty() && !digits.back())
        digits = digits.first(digits.size() - 1);
    return digits;
}

template <class Limb, class Wide>
std::span<const Limb> add(std::span<Limb> output, std::span<const Limb> low, std::span<const Limb> high) {
    if (low.size() < high.size())
        std::swap(low, high);
    Wide carry = 0;
    size_t i = 0;
    for (; i < high.size(); ++i) {
        carry += Wide(low[i]) + high[i];
        output[i] = Limb(carry);
        carry >>= limbBits<Limb>;
    }
    for (; i < low.size(); ++i) {
        carry += low[i];
        output[i] = Limb(carry);
        carry >>= limbBits<Limb>;
    }
    if (carry)
        output[i++] = Limb(carry);
    return std::span<const Limb>(output.first(i));
}

template <class Limb> void subtract(std::span<Limb> result, std::span<const Limb> value) {
    Limb borrow = 0;
    size_t i = 0;
    for (; i < value.size(); ++i) {
        const auto before = result[i];
        const auto digit = value[i];
        result[i] = before - digit - borrow;
        borrow = before < digit || (borrow && before == digit);
    }
    while (borrow) {
        assert(i < result.size());
        borrow = result[i++]-- == 0;
    }
}

template <class Limb, class Wide>
void addAt(std::span<Limb> result, std::span<const Limb> value, size_t position) {
    Wide carry = 0;
    for (auto word : value) {
        carry += Wide(result[position]) + word;
        result[position++] = Limb(carry);
        carry >>= limbBits<Limb>;
    }
    while (carry) {
        assert(position < result.size());
        carry += result[position];
        result[position++] = Limb(carry);
        carry >>= limbBits<Limb>;
    }
}

template <class Limb, class Wide>
void multiplySchoolbook(std::span<Limb> result, std::span<const Limb> left, std::span<const Limb> right) {
    if (left.size() > right.size())
        std::swap(left, right);
    if (left.empty()) {
        std::fill(result.begin(), result.end(), Limb(0));
        return;
    }
    assert(result.size() >= left.size() + right.size());
    Wide carry = 0;
    const auto first = left.front();
    for (size_t j = 0; j < right.size(); ++j) {
        carry += Wide(first) * right[j];
        result[j] = Limb(carry);
        carry >>= limbBits<Limb>;
    }
    result[right.size()] = Limb(carry);
    for (size_t i = 1; i < left.size(); ++i) {
        const auto word = left[i];
        carry = 0;
        if (word)
            for (size_t j = 0; j < right.size(); ++j) {
                carry += Wide(word) * right[j] + result[i + j];
                result[i + j] = Limb(carry);
                carry >>= limbBits<Limb>;
            }
        result[i + right.size()] = Limb(carry);
    }
    std::fill(result.begin() + left.size() + right.size(), result.end(), Limb(0));
}

template <class Limb, class Wide>
void multiplyLimbs(std::span<Limb> result, std::span<const Limb> left, std::span<const Limb> right,
              std::span<Limb> scratch) {
    left = significant(left);
    right = significant(right);
    if (!splitProduct(left.size(), right.size())) {
        multiplySchoolbook<Limb, Wide>(result, left, right);
        return;
    }

    // (low + high) products share one scratch block at each recursion level.
    // The outer terms are written directly into the result at their final offsets.
    const auto middle = std::max(left.size(), right.size()) / 2;
    const auto lowLeft = left.first(middle), highLeft = left.subspan(middle);
    const auto lowRight = right.first(middle), highRight = right.subspan(middle);
    auto low = result.first(2 * middle);
    auto high = result.subspan(2 * middle);
    multiplyLimbs<Limb, Wide>(low, lowLeft, lowRight, scratch);
    multiplyLimbs<Limb, Wide>(high, highLeft, highRight, scratch);

    auto take = [&](size_t size) {
        assert(size <= scratch.size());
        auto selected = scratch.first(size);
        scratch = scratch.subspan(size);
        return selected;
    };
    const auto sumLeft = add<Limb, Wide>(take(1 + std::max(lowLeft.size(), highLeft.size())), lowLeft, highLeft);
    const auto sumRight = add<Limb, Wide>(take(1 + std::max(lowRight.size(), highRight.size())), lowRight, highRight);
    auto cross = take(sumLeft.size() + sumRight.size());
    multiplyLimbs<Limb, Wide>(cross, sumLeft, sumRight, scratch);
    subtract(cross, significant<Limb>(low));
    subtract(cross, significant<Limb>(high));
    addAt<Limb, Wide>(result, significant<Limb>(cross), middle);
}

template <class Limb> size_t scratchSize(size_t left, size_t right) {
    if (!splitProduct(left, right))
        return 0;
    // A split uses at most 4 * (ceil(largest / 2) + 1) temporary limbs.
    // The largest operand at the next recursion level is at most ceil(largest / 2) + 1.
    const auto largest = std::max(left, right);
    constexpr auto maxElements = SIZE_MAX / sizeof(Limb);
    if (largest > (maxElements - 32) / 6)
        throw std::bad_array_new_length();
    return 6 * largest + 32;
}

#if defined(__SIZEOF_INT128__)
void multiplyFourLimbs(std::span<uint32_t, 8> result, std::span<const uint32_t, 4> left,
                       std::span<const uint32_t, 4> right) {
    auto pair = [](auto digits, size_t from) { return uint64_t(digits[from]) | (uint64_t(digits[from + 1]) << 32); };
    const uint64_t lowLeft = pair(left, 0), highLeft = pair(left, 2);
    const uint64_t lowRight = pair(right, 0), highRight = pair(right, 2);
    const auto low = __uint128_t(lowLeft) * lowRight;
    const auto acrossLeft = __uint128_t(lowLeft) * highRight;
    const auto acrossRight = __uint128_t(highLeft) * lowRight;
    const auto middle = (low >> 64) + uint64_t(acrossLeft) + uint64_t(acrossRight);
    const auto high = __uint128_t(highLeft) * highRight + (acrossLeft >> 64) + (acrossRight >> 64) + (middle >> 64);
    const std::array<uint64_t, 4> words{uint64_t(low), uint64_t(middle), uint64_t(high), uint64_t(high >> 64)};
    splitBigIntLimbs(result, words);
}

void multiplyWide(std::span<uint32_t> result, std::span<const uint32_t> left, std::span<const uint32_t> right) {
    const auto leftSize = (left.size() + 1) / 2;
    const auto rightSize = (right.size() + 1) / 2;
    const auto resultSize = leftSize + rightSize;
    const auto scratch = scratchSize<uint64_t>(leftSize, rightSize);
    if (resultSize > (SIZE_MAX / sizeof(uint64_t) - scratch) / 2)
        throw std::bad_array_new_length();
    const auto needed = resultSize * 2 + scratch;
    std::array<uint64_t, 64> small;
    auto large = needed > small.size() ? std::make_unique_for_overwrite<uint64_t[]>(needed) : nullptr;
    std::span<uint64_t> workspace(large ? large.get() : small.data(), needed);
    auto a = workspace.first(leftSize);
    auto b = workspace.subspan(leftSize, rightSize);
    auto digits = workspace.subspan(resultSize, resultSize);
    joinBigIntLimbs(a, left);
    joinBigIntLimbs(b, right);
    multiplyLimbs<uint64_t, __uint128_t>(digits, a, b, workspace.subspan(2 * resultSize));
    splitBigIntLimbs(result, digits);
}
#endif
} // namespace

BigInt BigInt::multiply(const BigInt &other) const {
    if (zero() || other.zero())
        return {};
    BigInt result;
    result.neg = neg != other.neg;
    result.words.resizeForOverwrite(words.size() + other.words.size());
    const auto output = multiplyInto(other, {result.words.begin(), result.words.size()});
    result.words.resizeForOverwrite(output.size());
    return result;
}

std::span<const uint32_t> BigInt::multiplyInto(const BigInt &other, std::span<uint32_t> output) const {
    if (zero() || other.zero())
        return {};
    auto left = digits(), right = other.digits();
    if (left.size() > right.size())
        std::swap(left, right);
    assert(output.size() >= left.size() + right.size());
    output = output.first(left.size() + right.size());
#if defined(__SIZEOF_INT128__)
    if (left.size() == 4 && right.size() == 4) {
        multiplyFourLimbs(output.first<8>(), left.first<4>(), right.first<4>());
        return significant<uint32_t>(output);
    }
#endif
    if (left.size() == 1 || output.size() <= 12) {
        multiplySchoolbook<uint32_t, uint64_t>(output, left, right);
    } else {
#if defined(__SIZEOF_INT128__)
        multiplyWide(output, left, right);
#else
        const auto count = scratchSize<uint32_t>(left.size(), right.size());
        auto scratch = std::make_unique_for_overwrite<uint32_t[]>(count);
        multiplyLimbs<uint32_t, uint64_t>(output, left, right, {scratch.get(), count});
#endif
    }
    return significant<uint32_t>(output);
}
} // namespace rockjs
