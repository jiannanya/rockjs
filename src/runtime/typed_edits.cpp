#include "runtime/object_payload.hpp"
#include "runtime/typed_array.hpp"
#include <algorithm>
#include <cstring>

namespace rockjs {
void TypedEdits::remember(const TypedView &view, RepeatedBytes bytes) {
    buffer = view.buffer;
    observation = payload<BufferObject>(view.buffer).beginObservation();
    run = bytes;
}

void TypedEdits::fill(const TypedView &view, uint32_t start, uint32_t count, Value value, AllocationBudget &budget) {
    auto &storage = payload<BufferObject>(view.buffer);
    const auto stride = elementSize(view.type);
    const auto low = view.offset + start * stride, high = low + count * stride;
    const bool track = high - low >= BufferBytes::minimumSnapshotBytes && storage.tracksWrites();
    if (track && buffer == view.buffer && observation == storage.currentObservation() &&
        run.period == stride && low >= run.first && high <= run.end) {
        // A write through another view can touch part of one element.
        // Inspect a clean word and round the dirty range out to whole words.
        const auto [a, b] = storage.changedRange();
        const bool clean = a >= high || b <= low;
        if (clean || a >= low + stride || b <= high - stride) {
            const auto sample = clean || a >= low + stride ? low : high - stride;
            std::byte encoded[8];
            encodeElement(view.type, value, encoded);
            if (!std::memcmp(storage.local().element(sample, stride), encoded, stride)) {
                if (clean)
                    return;
                const auto begin = (std::max(a, low) - low) / stride;
                const auto end = (std::min(b, high) - low + stride - 1) / stride;
                start += begin;
                count = end - begin;
            }
        }
    }
    if (track && count * stride >= BufferBytes::minimumSnapshotBytes) {
        std::byte encoded[8];
        encodeElement(view.type, value, encoded);
        const auto first = view.offset + start * stride;
        if (storage.editLocal().deferRange(0, first, count * stride, {encoded, stride}, budget)) {
            remember(view, {low, high, stride});
            return;
        }
    }
    if (view.bigElements())
        fillBigElements(view, start, count, value.big().low64());
    else
        fillElements(view, start, count, 1, value.asNumber());
    if (track)
        remember(view, {low, high, stride});
}

void TypedEdits::copyWithin(const TypedView &view, uint32_t to, uint32_t from, uint32_t count,
                            AllocationBudget &budget) {
    auto &storage = payload<BufferObject>(view.buffer);
    const auto stride = elementSize(view.type);
    const auto source = view.offset + from * stride, target = view.offset + to * stride;
    const auto size = count * stride;
    if (size < BufferBytes::minimumSnapshotBytes || !storage.tracksWrites()) {
        storage.copyTo(storage, source, target, size);
        return;
    }
    if ((source + size <= target || target + size <= source) &&
        storage.editLocal().deferRange(source, target, size, {}, budget))
        return;
    RepeatedBytes known;
    const bool repeated = buffer == view.buffer && observation == storage.currentObservation();
    if (repeated) {
        const auto [first, end] = storage.changedRange();
        known = run.excluding(first, end);
    }
    bool changed = false;
    auto result = moveRepeatedBytes(known, source, target, size, [&](auto input, auto output, auto length) {
        if (!repeated || !storage.editLocal().shiftWindow(input, output, length, budget))
            storage.copyTo(storage, input, output, length);
        changed = true;
    });
    if (changed && result.period)
        remember(view, result);
}
} // namespace rockjs
