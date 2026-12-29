#include "runtime/string_case.hpp"
#include "runtime/string_case_table.hpp"
#include "runtime/utf16.hpp"
#include <algorithm>
#include <span>

namespace rockjs {
namespace {
bool contains(std::span<const ContextRange> ranges, char32_t point) {
    auto it = std::lower_bound(ranges.begin(), ranges.end(), point,
                               [](auto range, char32_t c) { return range.last < c; });
    return it != ranges.end() && it->first <= point;
}
void appendPoint(std::u16string &out, char32_t c) {
    if (c > 0xffff) {
        out += char16_t(0xd800 + ((c - 0x10000) >> 10));
        out += char16_t(0xdc00 + ((c - 0x10000) & 1023));
    } else
        out += char16_t(c);
}
bool followedByCased(std::u16string_view s, size_t i) {
    while (i < s.size()) {
        auto c = utf16Point(s, i);
        if (!contains(ignorableRanges, c))
            return contains(casedRanges, c);
        i += c > 0xffff ? 2 : 1;
    }
    return false;
}
} // namespace
std::u16string convertStringCase(std::u16string_view input, bool upper) {
    std::u16string out;
    out.reserve(input.size());
    bool precedingCased = false;
    std::span<const CaseRange> ranges = upper ? std::span<const CaseRange>(upperRanges) : lowerRanges;
    std::span<const CaseExpansion> expansions =
        upper ? std::span<const CaseExpansion>(upperExpansions) : lowerExpansions;
    for (size_t i = 0; i < input.size();) {
        auto c = utf16Point(input, i);
        i += c > 0xffff ? 2 : 1;
        if (c < 128) {
            bool small = c >= 'a' && c <= 'z', capital = c >= 'A' && c <= 'Z';
            out += char16_t(upper && small ? c - 32 : !upper && capital ? c + 32 : c);
            if (c != '\'' && c != '.' && c != ':')
                precedingCased = small || capital;
            continue;
        }
        if (!upper && c == 0x03a3 && precedingCased && !followedByCased(input, i)) {
            out += char16_t(0x03c2);
        } else {
            auto expansion = std::lower_bound(expansions.begin(), expansions.end(), c,
                                              [](auto item, char32_t key) { return item.key < key; });
            if (expansion != expansions.end() && expansion->key == c) {
                for (auto point : expansion->points)
                    if (point)
                        appendPoint(out, point);
            } else {
                auto it = std::lower_bound(ranges.begin(), ranges.end(), c,
                                           [](auto range, char32_t key) { return range.end < key; });
                bool mapped = it != ranges.end() && it->start <= c && (c - it->start) % it->stride == 0;
                appendPoint(out, mapped ? char32_t(int(c) + it->delta) : c);
            }
        }
        if (!upper && !contains(ignorableRanges, c))
            precedingCased = contains(casedRanges, c);
    }
    return out;
}
} // namespace rockjs
