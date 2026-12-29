#include "runtime/regexp_unicode.hpp"
#include "runtime/regexp_fold_table.hpp"
#include <algorithm>
#include <iterator>

namespace rockjs {
namespace {
template <size_t N> auto lookup(const FoldPair (&table)[N], char32_t point) {
    return std::lower_bound(std::begin(table), std::end(table), point,
                            [](FoldPair entry, char32_t key) { return entry.key < key; });
}
} // namespace
char32_t simpleCaseFold(char32_t point) {
    if (point < 128)
        return point >= 'A' && point <= 'Z' ? point + 32 : point;
    auto it = lookup(foldMappings, point);
    return it != std::end(foldMappings) && it->key == point ? it->value : point;
}
bool rangesContain(std::span<const Regex::Range> ranges, char32_t point) {
    if (ranges.size() <= 4)
        return std::any_of(ranges.begin(), ranges.end(), [point](auto r) {
            return r.first <= point && point <= r.last;
        });
    auto it = std::lower_bound(ranges.begin(), ranges.end(), point,
                               [](auto range, char32_t key) { return range.last < key; });
    return it != ranges.end() && it->first <= point;
}

bool foldedRangesContain(std::span<const Regex::Range> ranges, char32_t point) {
    auto folded = simpleCaseFold(point);
    if (rangesContain(ranges, folded))
        return true;
    for (auto it = lookup(inverseFolds, folded); it != std::end(inverseFolds) && it->key == folded; ++it)
        if (rangesContain(ranges, it->value))
            return true;
    return false;
}

void normalizeRanges(std::vector<Regex::Range> &ranges) {
    if (ranges.size() < 2)
        return;
    std::sort(ranges.begin(), ranges.end(), [](auto a, auto b) { return a.first < b.first; });
    size_t written = 1;
    for (auto range : ranges) {
        auto &previous = ranges[written - 1];
        if (range.first <= previous.last + 1)
            previous.last = std::max(previous.last, range.last);
        else
            ranges[written++] = range;
    }
    ranges.resize(written);
}

void foldRanges(std::vector<Regex::Range> &ranges) {
    std::vector<Regex::Range> folded;
    for (auto [first, last] : ranges) {
        for (auto it = lookup(foldMappings, first);
             it != std::end(foldMappings) && it->key <= last; ++it) {
            if (first < it->key)
                folded.push_back({first, it->key - 1});
            folded.push_back({it->value, it->value});
            first = it->key + 1;
        }
        if (first <= last)
            folded.push_back({first, last});
    }
    normalizeRanges(folded);
    ranges = std::move(folded);
}
} // namespace rockjs
