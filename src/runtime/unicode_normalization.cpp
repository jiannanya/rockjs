#include "runtime/unicode_normalization.hpp"
#include "runtime/utf16.hpp"
#include <algorithm>
#include <cstdint>
#include <vector>

namespace rockjs {
namespace {
struct ValueRange { char32_t first, last; uint8_t value; };
struct Mapping { char32_t point; uint16_t offset; uint8_t length; };
struct Composition { uint64_t pair; char32_t result; };
#include "runtime/unicode_normalization_table.inc"

constexpr char32_t syllableBase = 0xac00, leadingBase = 0x1100, vowelBase = 0x1161, trailingBase = 0x11a7;
constexpr unsigned leadingCount = 19, vowelCount = 21, trailingCount = 28;
constexpr unsigned vowelTrailingCount = vowelCount * trailingCount;
constexpr unsigned syllableCount = leadingCount * vowelTrailingCount;

template<size_t Count>
unsigned rangeValue(const ValueRange (&table)[Count], char32_t point) {
    auto entry = std::lower_bound(std::begin(table), std::end(table), point,
                                  [](auto range, auto key) { return range.last < key; });
    return entry != std::end(table) && entry->first <= point ? entry->value : 0;
}

unsigned combiningClass(char32_t point) {
    return point < 0x300 ? 0 : rangeValue(canonicalClasses, point);
}

bool quicklyNormalized(std::u16string_view input, NormalizationForm form) {
    unsigned previous = 0;
    for (size_t i = 0; i < input.size();) {
        auto point = utf16Point(input, i);
        i += point > 0xffff ? 2 : 1;
        auto current = combiningClass(point);
        if ((current && previous > current) ||
            (point >= 0x80 && (rangeValue(quickCheck, point) & unsigned(form))))
            return false;
        previous = current;
    }
    return true;
}

char32_t compose(char32_t first, char32_t second) {
    unsigned leading = first - leadingBase, vowel = second - vowelBase;
    if (leading < leadingCount && vowel < vowelCount)
        return syllableBase + (leading * vowelCount + vowel) * trailingCount;
    unsigned syllable = first - syllableBase, trailing = second - trailingBase;
    if (syllable < syllableCount && syllable % trailingCount == 0 &&
        trailing && trailing < trailingCount)
        return first + trailing;
    auto key = (uint64_t(first) << 21) | second;
    auto entry = std::lower_bound(std::begin(composition), std::end(composition), key,
                                  [](auto candidate, auto pair) { return candidate.pair < pair; });
    return entry != std::end(composition) && entry->pair == key ? entry->result : 0;
}

class Decomposition {
    static constexpr uint32_t pointMask = 0x1fffff;
    std::vector<uint32_t> units;
    size_t firstMark = 0;
    unsigned previous = 0;
    bool reorder = false, compatibility;

    void finishMarks() {
        if (reorder) {
            std::stable_sort(units.begin() + firstMark, units.end(),
                             [](uint32_t a, uint32_t b) { return (a >> 24) < (b >> 24); });
            reorder = false;
        }
    }
    void append(char32_t point) {
        auto order = combiningClass(point);
        if (!order) {
            finishMarks();
            firstMark = units.size() + 1;
        } else if (previous > order) {
            reorder = true;
        }
        previous = order;
        units.push_back((order << 24) | point);
    }
    void decompose(char32_t point) {
        unsigned syllable = point - syllableBase;
        if (syllable < syllableCount) {
            append(leadingBase + syllable / vowelTrailingCount);
            append(vowelBase + (syllable % vowelTrailingCount) / trailingCount);
            if (unsigned trailing = syllable % trailingCount)
                append(trailingBase + trailing);
            return;
        }
        if (point >= 0xa0) {
            auto entry = std::lower_bound(std::begin(decomposition), std::end(decomposition), point,
                                          [](auto candidate, auto key) { return candidate.point < key; });
            if (entry != std::end(decomposition) && entry->point == point &&
                (compatibility || !(entry->length & 128))) {
                unsigned end = entry->offset + (entry->length & 127);
                for (unsigned i = entry->offset; i < end; ++i)
                    decompose(decompositionData[i]);
                return;
            }
        }
        append(point);
    }
    void composeOrdered() {
        size_t written = 0, starter = size_t(-1);
        unsigned blocker = 0;
        for (auto unit : units) {
            const unsigned order = unit >> 24;
            if (starter != size_t(-1) && (!blocker || blocker < order)) {
                if (auto combined = compose(units[starter] & pointMask, unit & pointMask)) {
                    units[starter] = combined;
                    continue;
                }
            }
            if (!order)
                starter = written;
            blocker = order;
            units[written++] = unit;
        }
        units.resize(written);
    }

  public:
    explicit Decomposition(bool compatibility) : compatibility(compatibility) {}
    std::u16string normalize(std::u16string_view input, bool recombine) {
        units.reserve(input.size());
        for (size_t i = 0; i < input.size();) {
            auto point = utf16Point(input, i);
            i += point > 0xffff ? 2 : 1;
            decompose(point);
        }
        finishMarks();
        if (recombine)
            composeOrdered();
        std::u16string result;
        result.reserve(units.size());
        for (auto unit : units) {
            auto point = unit & pointMask;
            if (point <= 0xffff) {
                result += char16_t(point);
            } else {
                point -= 0x10000;
                result += char16_t(0xd800 + (point >> 10));
                result += char16_t(0xdc00 + (point & 1023));
            }
        }
        return result;
    }
};
} // namespace

std::optional<std::u16string> normalizeUnicode(std::u16string_view input, NormalizationForm form) {
    if (quicklyNormalized(input, form))
        return {};
    const bool compatibility = form == NormalizationForm::NFKC || form == NormalizationForm::NFKD;
    const bool composed = form == NormalizationForm::NFC || form == NormalizationForm::NFKC;
    auto normalized = Decomposition(compatibility).normalize(input, composed);
    if (normalized == input)
        return {};
    return normalized;
}
} // namespace rockjs
