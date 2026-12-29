#include "runtime/regexp_set.hpp"
#include "runtime/regexp_unicode.hpp"
#include <algorithm>
#include <iterator>

namespace rockjs {
namespace {
std::vector<Regex::Range> subtractRanges(std::span<const Regex::Range> points,
                                        std::span<const Regex::Range> excluded) {
    std::vector<Regex::Range> result;
    auto other = excluded.begin();
    for (auto [first, last] : points) {
        for (; other != excluded.end() && other->first <= last; ++other) {
            if (first < other->first)
                result.push_back({first, other->first - 1});
            first = std::max(first, char32_t(other->last + 1));
            if (first > last)
                break;
        }
        if (first <= last)
            result.push_back({first, last});
    }
    return result;
}
} // namespace

void UnicodeClassSet::add(std::u32string word) {
    if (word.size() == 1) {
        points.push_back({word.front(), word.front()});
    } else {
        mayContainStrings = true;
        strings.push_back(std::move(word));
    }
}

void UnicodeClassSet::include(UnicodeClassSet other) {
    points.insert(points.end(), other.points.begin(), other.points.end());
    strings.insert(strings.end(), std::make_move_iterator(other.strings.begin()),
                   std::make_move_iterator(other.strings.end()));
    mayContainStrings |= other.mayContainStrings;
}

void UnicodeClassSet::intersect(const UnicodeClassSet &other) {
    std::vector<Regex::Range> ranges;
    auto a = points.begin();
    auto b = other.points.begin();
    while (a != points.end() && b != other.points.end()) {
        auto first = std::max(a->first, b->first), last = std::min(a->last, b->last);
        if (first <= last)
            ranges.push_back({first, last});
        if (a->last < b->last)
            ++a;
        else
            ++b;
    }
    points = std::move(ranges);
    std::vector<std::u32string> words;
    std::set_intersection(strings.begin(), strings.end(), other.strings.begin(), other.strings.end(),
                          std::back_inserter(words));
    strings = std::move(words);
    mayContainStrings &= other.mayContainStrings;
}

void UnicodeClassSet::subtract(const UnicodeClassSet &other) {
    points = subtractRanges(points, other.points);
    std::vector<std::u32string> words;
    std::set_difference(strings.begin(), strings.end(), other.strings.begin(), other.strings.end(),
                        std::back_inserter(words));
    strings = std::move(words);
}

void UnicodeClassSet::complement() {
    constexpr Regex::Range all[] = {{0, 0x10ffff}};
    points = subtractRanges(all, points);
}

void UnicodeClassSet::normalize() {
    normalizeRanges(points);
    std::sort(strings.begin(), strings.end());
    strings.erase(std::unique(strings.begin(), strings.end()), strings.end());
}
} // namespace rockjs
