#pragma once
#include <algorithm>
#include <cstdint>

namespace rockjs {
// For every i in [first, end - period), byte i equals byte i + period.
// A zero period records no information. A write may leave two valid
// fragments. Remember only the longer one to keep the metadata bounded.
struct RepeatedBytes {
    uint32_t first = 0, end = 0, period = 0;
    uint32_t size() const { return end - first; }
    RepeatedBytes excluding(uint32_t low, uint32_t high) const {
        if (low >= high || high <= first || low >= end)
            return *this;
        const auto left = std::max(low, first), right = std::min(high, end);
        return left - first > end - right ? RepeatedBytes{first, left, period}
                                         : RepeatedBytes{right, end, period};
    }
};

// The ranges are validated, nonempty and inside one local buffer. Determine
// which bytes are already equal, then preserve memmove order on either side.
// Return a proven periodic range in the *result*, without inspecting data.
template <class Move>
RepeatedBytes moveRepeatedBytes(RepeatedBytes run, uint32_t from, uint32_t to, uint32_t count, Move move) {
    if (from == to || !count)
        return run;
    const auto low = std::min(from, to), high = std::max(from, to);
    const auto distance = high - low;
    const bool aligned = run.period && distance % run.period == 0;
    const auto start = std::max(low, run.first), finish = std::min(high + count, run.end);
    if (aligned && finish > start && finish - start > distance) {
        const auto skipStart = start - low, skipEnd = finish - high;
        if (skipStart == 0 && skipEnd == count)
            return run;
        if (to < from && skipStart)
            move(from, to, skipStart);
        if (skipEnd < count)
            move(from + skipEnd, to + skipEnd, count - skipEnd);
        if (to > from && skipStart)
            move(from, to, skipStart);
    } else
        move(from, to, count);

    // At the exposed edge of overlapping ranges one block remains in
    // place and an identical copy now sits immediately beside it.
    RepeatedBytes result;
    if (distance <= count) {
        const auto edge = to > from ? from : to + count - distance;
        result = {edge, edge + 2 * distance, distance};
    }
    // The part of the old run inside the source moves with it. If the
    // shift is a whole number of periods, the untouched edge joins it.
    const auto a = std::max(from, run.first), b = std::min(from + count, run.end);
    if (a < b && b - a >= run.period) {
        RepeatedBytes moved{to + (a - from), to + (b - from), run.period};
        if (aligned && b - a >= distance) {
            if (to > from && a == from)
                moved.first = from;
            if (to < from && b == from + count)
                moved.end = from + count;
        }
        if (moved.size() >= result.size())
            result = moved;
    }
    return result;
}
} // namespace rockjs
