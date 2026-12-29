#include "runtime/array_order.hpp"
#include "runtime/object_payload.hpp"
#include "vm/machine.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <memory>
#include <numeric>

namespace rockjs {
namespace {
// Keys sort in unsigned order on either endian. Flip the sign bit for
// signed integers. Reverse negative floats, place -0 before +0, and place
// all NaNs in one final bucket without changing their payloads.
template <class Word> struct OrderKey {
    Word sign, infinity;

    Word operator()(Word bits) const {
        if (infinity == 0)
            return bits ^ sign;
        if ((bits & ~sign) > infinity)
            return Word(~Word(0));
        return bits & sign ? Word(~bits) : Word(bits ^ sign);
    }
};

// Access external or shared buffers without assuming alignment or creating
// a typed C++ pointer to an array of bytes.
template <class Word> struct WordRange {
    std::span<std::byte> bytes;
    struct Reference {
        std::byte *address;
        operator Word() const {
            Word value;
            std::memcpy(&value, address, sizeof(Word));
            return value;
        }
        void store(Word value) const { std::memcpy(address, &value, sizeof(Word)); }
        friend void swap(Reference a, Reference b) {
            Word value = a;
            a.store(b);
            b.store(value);
        }
    };
    static constexpr size_t width = sizeof(Word);
    size_t size() const { return bytes.size() / width; }
    Reference operator[](size_t i) const { return {bytes.data() + i * width}; }
    Reference front() const { return {bytes.data()}; }
    WordRange first(size_t n) const { return {bytes.first(n * width)}; }
    WordRange last(size_t n) const { return {bytes.last(n * width)}; }
    WordRange slice(size_t i, size_t n) const { return {bytes.subspan(i * width, n * width)}; }
};

// The usual numeric keys are one-to-one. Distinct NaN payloads with the
// same key are observable through another view of the buffer.
template <class Word> bool distinctNaNs(WordRange<Word> data, OrderKey<Word> key) {
    Word first = 0;
    for (size_t i = 0; i < data.size(); ++i) {
        const Word bits = data[i];
        if ((bits & ~key.sign) <= key.infinity)
            continue;
        if (first && bits != first)
            return true;
        first = bits;
    }
    return false;
}

// Most-significant-byte radix sort. Each displaced word goes directly to
// its final bucket, closing the cycle at the original position. Each level
// consumes a byte of the key, bounding recursion by the element width.
template <class Word> void partitionWords(WordRange<Word> data, OrderKey<Word> key) {
    const size_t size = data.size();
    if (size <= 32) {
        for (size_t i = 1; i < size; ++i) {
            const Word word = data[i], order = key(word);
            size_t j = i;
            while (j && key(data[j - 1]) > order) {
                data[j].store(data[j - 1]);
                --j;
            }
            if (j != i)
                data[j].store(word);
        }
        return;
    }

    Word previous = key(data.front()), varying = 0;
    bool sorted = true;
    for (size_t i = 1; i < size; ++i) {
        Word current = key(data[i]);
        sorted &= previous <= current;
        varying |= previous ^ current;
        previous = current;
    }
    if (sorted)
        return;

    unsigned shift = (std::bit_width(varying) - 1) & ~7u;
    auto bucket = [&](Word bits) { return (key(bits) >> shift) & 255; };
    std::array<uint32_t, 256> ends{};
    for (size_t i = 0; i < size; ++i)
        ++ends[bucket(data[i])];
    if constexpr (sizeof(Word) == 1) {
        auto *p = data.bytes.data();
        for (unsigned i = 0; i < ends.size(); ++i) {
            std::memset(p, i ^ key.sign, ends[i]);
            p += ends[i];
        }
        return;
    }
    std::array<uint32_t, 256> next;
    uint32_t offset = 0;
    for (unsigned i = 0; i < ends.size(); ++i) {
        next[i] = offset;
        offset += ends[i];
        ends[i] = offset;
    }
    for (unsigned i = 0; i + 1 < ends.size(); ++i) {
        while (next[i] < ends[i]) {
            auto origin = data[next[i]++];
            Word held = origin;
            auto dest = bucket(held);
            if (dest == i)
                continue;
            do {
                auto slot = data[next[dest]++];
                Word displaced = slot;
                slot.store(held);
                held = displaced;
                dest = bucket(held);
            } while (dest != i);
            origin.store(held);
        }
    }
    if (shift) {
        uint32_t begin = 0;
        for (auto end : ends) {
            if (end - begin > 1)
                partitionWords(data.slice(begin, end - begin), key);
            begin = end;
        }
    }
}

template <class Word> void orderWords(std::span<std::byte> bytes, OrderKey<Word> key, bool compat = false) {
    WordRange<Word> data{bytes};
    if (compat && data.size() > 6 && distinctNaNs(data, key)) {
        orderArrayEntries(data, [&](Word a, Word b) {
            auto x = key(a), y = key(b);
            return int(x > y) - int(x < y);
        });
        return;
    }
    partitionWords(data, key);
}

void orderElements(ElementType type, std::span<std::byte> bytes, bool compat) {
    using E = ElementType;
    switch (type) {
    case E::U8:
    case E::Clamped:
        return orderWords<uint8_t>(bytes, {0, 0});
    case E::I8:
        return orderWords<uint8_t>(bytes, {0x80, 0});
    case E::U16:
        return orderWords<uint16_t>(bytes, {0, 0});
    case E::I16:
        return orderWords<uint16_t>(bytes, {0x8000, 0});
    case E::F16:
        return orderWords<uint16_t>(bytes, {0x8000, 0x7c00}, compat);
    case E::U32:
        return orderWords<uint32_t>(bytes, {0, 0});
    case E::I32:
        return orderWords<uint32_t>(bytes, {0x80000000, 0});
    case E::F32:
        return orderWords<uint32_t>(bytes, {0x80000000, 0x7f800000}, compat);
    case E::BigU64:
        return orderWords<uint64_t>(bytes, {0, 0});
    case E::BigI64:
        return orderWords<uint64_t>(bytes, {UINT64_C(1) << 63, 0});
    case E::F64:
        return orderWords<uint64_t>(bytes, {UINT64_C(1) << 63, UINT64_C(0x7ff0000000000000)}, compat);
    }
}
} // namespace

void Machine::sortTyped(const TypedView &source, const TypedView &dest, uint32_t length, Value compare) {
    if (!length)
        return;
    const auto width = elementSize(source.type);
    const auto size = size_t(length) * width;
    auto &input = payload<BufferObject>(source.buffer);
    auto &output = payload<BufferObject>(dest.buffer);
    if (compare.is(Tag::Undefined)) {
        if (&source != &dest)
            input.copyTo(output, source.offset, dest.offset, size);
        if (length > 1)
            output.editBytes([&](auto bytes) {
                orderElements(dest.type, bytes.subspan(dest.offset, size), program.quickJSCompatibility);
            });
        return;
    }
    if (!program.quickJSCompatibility) {
        std::vector<Value> values;
        values.reserve(length);
        for (uint32_t i = 0; i < length; ++i)
            values.push_back(typedElement(source, i));
        sortValues(values, compare);
        for (uint32_t i = 0; i < length; ++i)
            setTypedElement(dest, i, values[i]);
        return;
    }

    // Release the storage lock before invoking JS. A comparison can detach,
    // grow or overwrite the source. Recheck the destination after the last
    // callback and commit only the prefix that still fits.
    if (length == 1) {
        if (&source != &dest)
            input.copyTo(output, source.offset, dest.offset, size);
        return;
    }
    auto snapshot = std::make_unique_for_overwrite<std::byte[]>(size);
    input.withBytes([&](auto bytes) { std::memcpy(snapshot.get(), bytes.data() + source.offset, size); });
    std::vector<Value> bigValues;
    if (source.bigElements()) {
        bigValues.reserve(length);
        for (uint32_t i = 0; i < length; ++i) {
            uint64_t bits;
            std::memcpy(&bits, snapshot.get() + size_t(i) * width, sizeof(bits));
            bigValues.push_back(typedBigInt(source.type, bits));
        }
    }
    auto read = [&](uint32_t i) {
        if (!bigValues.empty())
            return bigValues[i];
        double n = decodeElement(source.type, snapshot.get() + size_t(i) * width);
        return source.numericValue(n, true, heap);
    };
    std::vector<uint32_t> indices(length);
    std::iota(indices.begin(), indices.end(), 0u);
    orderArrayEntries(std::span(indices), [&](uint32_t a, uint32_t b) {
        Value pair[] = {read(a), read(b)};
        double order = number(call(compare, {}, pair));
        if (order < 0 || order > 0)
            return order < 0 ? -1 : 1;
        return a < b ? -1 : 1;
    });
    const auto count = std::min(length, dest.length());
    if (!count || dest.immutable())
        return;
    output.editBytes([&](auto bytes) {
        auto *p = bytes.data() + dest.offset;
        for (uint32_t i = 0; i < count; ++i)
            std::memcpy(p + size_t(i) * width, snapshot.get() + size_t(indices[i]) * width, width);
    });
}
} // namespace rockjs
