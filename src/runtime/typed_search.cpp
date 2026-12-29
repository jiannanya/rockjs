#include "runtime/data_view.hpp"
#include "runtime/object_payload.hpp"
#include "runtime/typed_array.hpp"
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace rockjs {
namespace {
// Combine eight comparisons before testing the result. This is a presence
// check only. The caller determines which occurrence to return.
constexpr unsigned byteBlock = 128;
bool mayContainByte(const std::byte *block, uint8_t value) {
#if defined(__aarch64__) && defined(__ARM_NEON)
    const auto needle = vdupq_n_u8(value);
    auto match = [&](int i) {
        return vceqq_u8(vld1q_u8(reinterpret_cast<const uint8_t *>(block + i)), needle);
    };
    auto lo = vorrq_u8(vorrq_u8(match(0), match(16)), vorrq_u8(match(32), match(48)));
    auto hi = vorrq_u8(vorrq_u8(match(64), match(80)), vorrq_u8(match(96), match(112)));
    return vmaxvq_u8(vorrq_u8(lo, hi)) != 0;
#elif defined(__SSE2__)
    const auto needle = _mm_set1_epi8(char(value));
    auto match = [&](int i) {
        return _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i *>(block + i)), needle);
    };
    auto lo = _mm_or_si128(_mm_or_si128(match(0), match(16)), _mm_or_si128(match(32), match(48)));
    auto hi = _mm_or_si128(_mm_or_si128(match(64), match(80)), _mm_or_si128(match(96), match(112)));
    return _mm_movemask_epi8(_mm_or_si128(lo, hi)) != 0;
#else
    (void)block;
    (void)value;
    return true;
#endif
}

struct SearchRange {
    const std::byte *data;
    uint32_t begin, end;
    bool reverse;

    template<class Word, class Predicate> int32_t scan(Predicate matches) const {
        // Load blocks without assuming alignment or the effective type of
        // the backing store. Only inspect individual lanes in a hit block.
        constexpr uint32_t width = 64 / sizeof(Word);
        auto lo = begin, hi = end;
        while (hi - lo >= width) {
            const auto first = reverse ? hi - width : lo;
            std::array<Word, width> words;
            std::memcpy(words.data(), data + size_t(first) * sizeof(Word), sizeof(words));
            bool hit = false;
            for (auto word : words)
                hit |= matches(word);
            if (hit) {
                lo = first;
                hi = first + width;
                break;
            }
            if (reverse)
                hi -= width;
            else
                lo += width;
        }
        while (lo < hi) {
            const auto at = reverse ? --hi : lo++;
            Word word;
            std::memcpy(&word, data + size_t(at) * sizeof(Word), sizeof(Word));
            if (matches(word))
                return int32_t(at);
        }
        return -1;
    }

    int32_t findByte(uint8_t value) const {
        auto lo = begin, hi = end;
        while (hi - lo >= byteBlock) {
            if (mayContainByte(data + (reverse ? hi - byteBlock : lo), value))
                break;
            if (reverse)
                hi -= byteBlock;
            else
                lo += byteBlock;
        }
        if (reverse)
            return SearchRange{data, lo, hi, true}.scan<uint8_t>([value](uint8_t x) { return x == value; });
        const auto *p = std::memchr(data + lo, value, hi - lo);
        return p ? int32_t(static_cast<const std::byte *>(p) - data) : -1;
    }

    template<class Word> int32_t find(Word value) const {
        if constexpr (sizeof(Word) == 1)
            return findByte(uint8_t(value));
        return scan<Word>([value](Word x) { return x == value; });
    }

    template<class Integer> int32_t integer(double value) const {
        // A search needle is compared as a number, never truncated or
        // wrapped as it would be when writing to the view.
        if (!(value >= std::numeric_limits<Integer>::min() && value <= std::numeric_limits<Integer>::max())
            || value != std::trunc(value))
            return -1;
        return find(Integer(value));
    }

    template<class Float> int32_t floating(double value, bool matchNaN) const {
        if (std::isnan(value))
            return matchNaN ? scan<Float>([](Float x) { return std::isnan(x); }) : -1;
        const Float target = Float(value);
        return double(target) == value ? find(target) : -1;
    }

    int32_t half(double value, bool matchNaN) const {
        if (std::isnan(value))
            return matchNaN ? scan<uint16_t>([](uint16_t x) { return (x & 0x7fff) > 0x7c00; }) : -1;
        if (value == 0)
            return scan<uint16_t>([](uint16_t x) { return !(x & 0x7fff); });
        auto bits = encodeHalf(value);
        return decodeHalf(bits) == value ? find(bits) : -1;
    }
};

int32_t findTypedElement(const TypedView &view, Value needle, uint32_t begin, uint32_t end, bool reverse,
                         bool matchNaN, bool quickJSCompatibility) {
    if (!needle.is(view.bigElements() ? Tag::BigInt : Tag::Number))
        return -1;
    const auto &store = payload<BufferObject>(view.buffer);
    return store.withBytes([&](auto bytes) -> int32_t {
        const SearchRange range{bytes.data() + view.offset, begin, end, reverse};
        using T = ElementType;
        if (view.bigElements()) {
            const auto n = needle.big();
            if (view.type == T::BigI64 ? !n.asInt64() : n.negative() || n.bits() > 64)
                return -1;
            return range.find(n.low64());
        }
        const double n = needle.asNumber();
        switch (view.type) {
        case T::I8:
            // QuickJS 2026-06-04 misses negative signed bytes only in
            // reverse searches. Forward searches use signed values.
            if (reverse && quickJSCompatibility && n < 0)
                return -1;
            return range.integer<int8_t>(n);
        case T::U8:
        case T::Clamped:
            return range.integer<uint8_t>(n);
        case T::I16:
            return range.integer<int16_t>(n);
        case T::U16:
            return range.integer<uint16_t>(n);
        case T::I32:
            return range.integer<int32_t>(n);
        case T::U32:
            return range.integer<uint32_t>(n);
        case T::F16:
            return range.half(n, matchNaN);
        case T::F32:
            return range.floating<float>(n, matchNaN);
        case T::F64:
            return range.floating<double>(n, matchNaN);
        default:
            return -1;
        }
    });
}
} // namespace

int32_t TypedSearch::find(const TypedView &view, Value needle, uint32_t begin, uint32_t end, bool reverse,
                          bool matchNaN, bool quickJSCompatibility) {
    auto &storage = payload<BufferObject>(view.buffer);
    const bool number = !view.bigElements() && needle.is(Tag::Number);
    if (source == &view && number && needle.asNumber() == value && reverse == backwards &&
        begin >= first && end <= limit && storage.unchangedSince(observation)) {
        // A previous scan proves absence only up to its first hit. A
        // narrower search starting beyond that hit must inspect new bytes.
        if (found < 0)
            return -1;
        const auto hit = uint32_t(found);
        if (begin <= hit && hit < end)
            return found;
        if (reverse ? begin > hit : end <= hit)
            return -1;
    }
    const auto result = findTypedElement(view, needle, begin, end, reverse, matchNaN, quickJSCompatibility);
    if (number && storage.tracksWrites()) {
        const auto scanned = result < 0 ? end - begin
                             : reverse ? end - uint32_t(result) : uint32_t(result) + 1 - begin;
        if (scanned >= BufferBytes::minimumSnapshotBytes / elementSize(view.type)) {
            source = &view;
            observation = storage.observeContents();
            value = needle.asNumber(); // NaN never hits, so includes and indexOf remain distinct.
            first = begin;
            limit = end;
            found = result;
            backwards = reverse;
        }
    }
    return result;
}
} // namespace rockjs
