#pragma once
#include <algorithm>
#include <cstddef>
#include <span>
#include <utility>

namespace rockjs {
// The QuickJS dialect exposes comparison order through callbacks and NaN
// payloads. Use the median of three quarter points, preserving the order
// of the probes. The smaller side recurses, bounding stack use even for
// inconsistent comparators. Each iteration removes at least its pivot.
template <class Range, class Compare> void orderArrayEntries(Range items, const Compare &compare) {
    using std::swap;
    while (items.size() > 6) {
        const size_t step = items.size() / 4;
        const bool ab = compare(items[step], items[2 * step]) < 0;
        const int bc = compare(items[2 * step], items[3 * step]);
        size_t pivot = 2 * step;
        if (ab ? bc >= 0 : bc <= 0)
            pivot = (compare(items[step], items[3 * step]) < 0) == ab ? 3 * step : step;
        swap(items.front(), items[pivot]);

        // Collect ties at the ends during the scan, then swap them into
        // the middle. An origin index breaks ties for user comparisons.
        size_t low = 1, high = items.size();
        size_t prefix = 1, suffix = high;
        while (low < high) {
            const int lower = compare(items.front(), items[low]);
            if (lower >= 0) {
                if (!lower)
                    swap(items[prefix++], items[low]);
                ++low;
                continue;
            }
            while (--high > low) {
                const int upper = compare(items.front(), items[high]);
                if (upper > 0)
                    break;
                if (!upper)
                    swap(items[--suffix], items[high]);
            }
            if (low < high)
                swap(items[low++], items[high]);
        }
        const size_t smaller = low - prefix, larger = suffix - low;
        const size_t front = std::min(prefix, smaller);
        const size_t back = std::min(items.size() - suffix, larger);
        for (size_t i = 0; i < front; ++i)
            swap(items[i], items[low - front + i]);
        for (size_t i = 0; i < back; ++i)
            swap(items[low + i], items[items.size() - back + i]);
        auto left = items.first(smaller);
        auto right = items.last(larger);
        if (left.size() > right.size())
            swap(left, right);
        orderArrayEntries(left, compare);
        items = right;
    }
    for (size_t i = 1; i < items.size(); ++i) {
        for (size_t j = i; j && compare(items[j - 1], items[j]) > 0; --j)
            swap(items[j - 1], items[j]);
    }
}
} // namespace rockjs
