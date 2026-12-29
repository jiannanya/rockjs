#include "runtime/object_payload.hpp"
#include "runtime/typed_encoding.hpp"
#include <algorithm>
#include <cstring>
#include <vector>

namespace rockjs {
namespace {
// Integer-to-integer conversion is exact in Number. Dispatch outside
// the loop so the compiler can narrow or extend a block of elements at once.
template <typename Source, typename Target, bool clamp = false>
void convertWords(std::byte *dest, const std::byte *source, size_t count, bool backward = false) {
    for (size_t n = 0; n < count; ++n) {
        const auto i = backward ? count - 1 - n : n;
        Source value;
        std::memcpy(&value, source + i * sizeof(Source), sizeof(Source));
        Target result;
        if constexpr (clamp)
            result = Target(std::clamp<int64_t>(value, 0, 255));
        else
            result = Target(value);
        std::memcpy(dest + i * sizeof(Target), &result, sizeof(Target));
    }
}

// All integer element types fit exactly in a Number. Dispatch once per
// range so widening conversions do not repeatedly decode the source tag.
template <class Float>
void integerToFloat(ElementType from, std::byte *out, const std::byte *in, size_t count, bool backward) {
    switch (from) {
    case ElementType::I8:
        return convertWords<int8_t, Float>(out, in, count, backward);
    case ElementType::U8:
    case ElementType::Clamped:
        return convertWords<uint8_t, Float>(out, in, count, backward);
    case ElementType::I16:
        return convertWords<int16_t, Float>(out, in, count, backward);
    case ElementType::U16:
        return convertWords<uint16_t, Float>(out, in, count, backward);
    case ElementType::I32:
        return convertWords<int32_t, Float>(out, in, count, backward);
    case ElementType::U32:
        return convertWords<uint32_t, Float>(out, in, count, backward);
    default:
        std::abort();
    }
}

void convertIntegers(ElementType to, std::byte *dest, ElementType from, const std::byte *source, size_t count) {
    const unsigned stride = elementSize(from), width = elementSize(to);
    if (to == ElementType::Clamped && from != ElementType::U8) {
        switch (from) {
        case ElementType::I8: return convertWords<int8_t, uint8_t, true>(dest, source, count);
        case ElementType::I16: return convertWords<int16_t, uint8_t, true>(dest, source, count);
        case ElementType::U16: return convertWords<uint16_t, uint8_t, true>(dest, source, count);
        case ElementType::I32: return convertWords<int32_t, uint8_t, true>(dest, source, count);
        default: return convertWords<uint32_t, uint8_t, true>(dest, source, count);
        }
    }
    // Equal widths preserve every bit, even when the signedness changes.
    if (width == stride) {
        std::memcpy(dest, source, count * width);
        return;
    }
    if (width < stride) {
        if (width == 2)
            return convertWords<uint32_t, uint16_t>(dest, source, count);
        if (stride == 2)
            return convertWords<uint16_t, uint8_t>(dest, source, count);
        return convertWords<uint32_t, uint8_t>(dest, source, count);
    }
    if (width == 2) {
        if (from == ElementType::I8)
            return convertWords<int8_t, uint16_t>(dest, source, count);
        return convertWords<uint8_t, uint16_t>(dest, source, count);
    }
    switch (from) {
    case ElementType::I8: return convertWords<int8_t, uint32_t>(dest, source, count);
    case ElementType::I16: return convertWords<int16_t, uint32_t>(dest, source, count);
    case ElementType::U16: return convertWords<uint16_t, uint32_t>(dest, source, count);
    default: return convertWords<uint8_t, uint32_t>(dest, source, count);
    }
}

template <typename Read>
void encodeRange(ElementType type, std::byte *out, size_t count, Read read) {
    withNumericEncoder(type, [&](auto encode) {
        for (size_t i = 0; i < count; ++i) {
            const auto value = encode(read(i));
            std::memcpy(out + i * sizeof(value), &value, sizeof(value));
        }
    });
}
} // namespace

bool storePrimitiveElements(const TypedView &dest, uint32_t offset, std::span<const Value> values) {
    if (values.empty())
        return true;
    auto &storage = payload<BufferObject>(dest.buffer);
    const auto expected = dest.bigElements() ? Tag::BigInt : Tag::Number;
    // Validate the entire span before writing anything. A hole, getter or
    // object coercion can observe prior writes or resize the destination.
    const auto matches = [expected](Value v) { return v.is(expected); };
    if (storage.shared() || !std::all_of(values.begin(), values.end(), matches))
        return false;
    auto *out = storage.editLocal().data() + dest.offset + size_t(offset) * elementSize(dest.type);
    if (dest.bigElements()) {
        for (size_t i = 0; i < values.size(); ++i) {
            const uint64_t word = values[i].big().low64();
            std::memcpy(out + 8 * i, &word, 8);
        }
    } else
        encodeRange(dest.type, out, values.size(), [&](size_t i) { return values[i].asNumber(); });
    return true;
}

void copyTypedElements(const TypedView &dest, uint32_t offset, const TypedView &source, uint32_t count,
                       TypedCopyOrder order) {
    if (!count)
        return;
    const auto &input = payload<BufferObject>(source.buffer);
    auto &output = payload<BufferObject>(dest.buffer);
    const auto width = elementSize(dest.type);
    const auto start = dest.offset + size_t(offset) * width;
    if (source.type == dest.type || dest.bigElements()) {
        input.copyTo(output, source.offset, start, size_t(count) * width, order == TypedCopyOrder::Forward);
        return;
    }
    const auto stride = elementSize(source.type);
    const bool overlap = order == TypedCopyOrder::Snapshot && input.aliases(output) &&
                         start < source.offset + size_t(count) * stride &&
                         source.offset < start + size_t(count) * width;
    // An integer-to-float store is at least as wide as its source.
    // Starting at or above the source, backwards stores cannot clobber
    // unread elements. Keep observable forward order and complex overlaps
    // on the general path. Acquire pointers after detaching writable bytes.
    if (source.type <= ElementType::U32 &&
        (dest.type == ElementType::F32 || dest.type == ElementType::F64) && !input.shared() &&
        !output.shared() && !input.local().external() && !output.local().external() &&
        (!input.aliases(output) ||
         (order == TypedCopyOrder::Snapshot && (!overlap || start >= source.offset))) &&
        (input.aliases(output) || input.local().contiguousData())) {
        // Editing an alias flushes its pending ranges. Use that same
        // materialized base for reads, even after a deferred fill.
        auto *base = output.editLocal().data();
        auto *out = base + start;
        const auto *in = (input.aliases(output) ? base : input.local().contiguousData()) + source.offset;
        if (dest.type == ElementType::F32)
            return integerToFloat<float>(source.type, out, in, count, overlap);
        return integerToFloat<double>(source.type, out, in, count, overlap);
    }
    // Different element widths can overwrite unread input. Take the
    // snapshot before the first store, including for shared buffer aliases.
    std::vector<double> snapshot;
    if (overlap) {
        snapshot.reserve(count);
        for (uint32_t i = 0; i < count; ++i)
            snapshot.push_back(readElement(source, i));
    }
    if (input.shared() || output.shared()) {
        for (uint32_t i = 0; i < count; ++i)
            writeElement(dest, offset + i, overlap ? snapshot[i] : readElement(source, i));
        return;
    }
    auto *out = output.editLocal().data() + start;
    if (overlap)
        encodeRange(dest.type, out, count, [&](size_t i) { return snapshot[i]; });
    else {
        const auto &bytes = input.local();
        // Writable local snapshots have detached by now. Keep shared, external,
        // overlapping or deferred ranges on the observable element path.
        if (source.type <= ElementType::U32 && dest.type <= ElementType::U32 &&
            !input.aliases(output) && !bytes.external() && !output.local().external()) {
            if (const auto *data = bytes.contiguousData())
                return convertIntegers(dest.type, out, source.type, data + source.offset, count);
        }
        auto read = [&](size_t i) {
            return decodeElement(source.type, bytes.element(source.offset + i * stride, stride));
        };
        if (dest.type == ElementType::Clamped && source.type <= ElementType::U32) {
            // Integer sources have neither fractional ties nor NaNs.
            for (size_t i = 0; i < count; ++i)
                out[i] = std::byte(uint8_t(std::clamp(read(i), 0., 255.)));
        } else
            encodeRange(dest.type, out, count, read);
    }
}

void TypedCopyRecord::transfer(const TypedView &dest, uint32_t offset, const TypedView &src,
                               uint32_t length, AllocationBudget &budget) {
    auto &input = payload<BufferObject>(src.buffer);
    auto &output = payload<BufferObject>(dest.buffer);
    const uint32_t stride = elementSize(src.type), width = elementSize(dest.type);
    const uint32_t start = dest.offset + offset * width;
    Key next{src.buffer, dest.buffer, input.currentObservation(), output.currentObservation(),
             src.offset, length, src.type, dest.type};
    uint32_t first = 0, end = length;
    if (last == next) {
        // Round partial writes through byte aliases out to whole elements,
        // in each buffer's own coordinate system, then take their union.
        first = length;
        end = 0;
        auto include = [&](const BufferStorage &storage, uint32_t base, uint32_t size) {
            auto [a, b] = storage.changedRange();
            const auto limit = base + length * size;
            if (a < limit && b > base) {
                first = std::min(first, (std::max(a, base) - base) / size);
                end = std::max(end, (std::min(b, limit) - base + size - 1) / size);
            }
        };
        include(input, src.offset, stride);
        include(output, target, width);
        // Reuse the old converted span when the destination slides. Shifting
        // preserves both exterior ranges. Repair changed elements afterwards.
        if (start != target && (first != 0 || end != length) &&
            !output.editLocal().shiftWindow(target, start, length * width, budget)) {
            first = 0;
            end = length;
        }
    }
    if (first < end) {
        const auto position = src.offset + first * stride;
        const TypedView range{src.buffer, src.type, position, end - first, src.offset + end * stride};
        copyTypedElements(dest, offset + first, range, end - first);
    }
    next.inputObservation = input.observeContents();
    next.outputObservation = output.observeContents();
    last = next;
    target = start;
}
} // namespace rockjs
