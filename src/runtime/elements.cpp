#include "runtime/elements.hpp"
#include <cassert>
#include <limits>
#include <new>
#include <stdexcept>

namespace rockjs {
DenseElements::Buffer DenseElements::makeBuffer(size_t count) {
    if (!count)
        return {};
    if (count > std::numeric_limits<size_t>::max() / sizeof(Value))
        throw std::bad_array_new_length();
    Buffer data(static_cast<Value *>(allocation::allocate(count * sizeof(Value))));
    if (!data)
        throw std::bad_alloc();
    return data;
}
DenseElements::Buffer DenseElements::copyBuffer(std::span<const Value> values) {
    auto data = makeBuffer(values.size());
    if (data)
        std::uninitialized_copy(values.begin(), values.end(), data.get());
    return data;
}
void DenseElements::adoptBuffer(AllocationBudget &allocations, Buffer data, uint32_t count) {
    assert(data && count > inlineCapacity);
    const auto bytes = size_t(count) * sizeof(Value);
    if (auto *account = allocations.account())
        account->reserve(bytes);
    releaseOwned();
    auto *trace = allocations.allocationTrace();
    auto *observer = trace || allocations.account() ? &allocations : nullptr;
    std::construct_at(&external, External{.data = data.release(), .observer = observer});
    length = capacity = count;
    allocations.chargeStorage(bytes);
    if (trace) [[unlikely]]
        trace->allocated(external.data, bytes);
}
void DenseElements::shareLiteral(std::span<const Value> values, Cell &owner) {
    releaseOwned();
    std::construct_at(&external, External{.data = values.data(), .owner = &owner});
    length = values.size();
    capacity = 0;
}
void DenseElements::ensureWritable(AllocationBudget &allocations, size_t required, size_t capacityHint) {
    auto n = std::max<size_t>(length, required);
    if (n <= inlineCapacity) {
        if (borrowed()) {
            const auto *source = external.data;
            std::construct_at(&small);
            std::copy_n(source, length, small.data());
        }
        capacity = inlineCapacity;
        return;
    }
    if (n > UINT32_MAX)
        throw std::length_error("dense element capacity exceeded");
    size_t growth = capacity + std::min(capacity / 2, UINT32_MAX - capacity);
    size_t next = std::max(n, std::min(growth, capacityHint));
    if (next > std::numeric_limits<size_t>::max() / sizeof(Value))
        throw std::bad_array_new_length();
    const auto bytes = next * sizeof(Value);
    // Let the allocator grow the private backing in place when possible.
    // Inline cells and shared literals keep their backing while we copy.
    const bool exterior = capacity > inlineCapacity;
    auto *trace = allocations.allocationTrace();
    Reservation charge(allocations.account(), bytes - ownedBytes());
    const auto previous = exterior && trace ? reinterpret_cast<uintptr_t>(external.data) : 0;
    auto *buffer = static_cast<Value *>(exterior ? allocation::resize(const_cast<Value *>(external.data), bytes)
                                                : allocation::allocate(bytes));
    if (!buffer)
        throw std::bad_alloc();
    if (!exterior)
        std::uninitialized_copy_n(data(), length, buffer);
    charge.commit();
    auto *observer = trace || allocations.account() ? &allocations : nullptr;
    std::construct_at(&external, External{.data = buffer, .observer = observer});
    allocations.chargeStorage((next - capacity) * sizeof(Value));
    capacity = uint32_t(next);
    if (trace) [[unlikely]] {
        if (previous)
            trace->released(previous);
        trace->allocated(buffer, bytes);
    }
}
void DenseElements::resize(AllocationBudget &allocations, size_t n, Value fill) {
    if (n > length) {
        if (n > capacity)
            ensureWritable(allocations, n);
        std::uninitialized_fill_n(owned() + length, n - length, fill);
    }
    // A list may stay reachable long after a bulk truncation. Return
    // large unused buffers without reallocating for ordinary size changes.
    if (n < length && capacity >= 4096 && n <= capacity / 8) {
        if (n <= inlineCapacity) {
            std::array<Value, inlineCapacity> kept{};
            std::copy_n(data(), n, kept.data());
            releaseOwned();
            std::construct_at(&small, kept);
            capacity = inlineCapacity;
        } else {
            const auto bytes = n * sizeof(Value);
            const auto old = reinterpret_cast<uintptr_t>(external.data);
            // Shrinking is optional. If realloc fails the old buffer and
            // its full charge remain valid.
            if (auto *buffer = allocation::resize(const_cast<Value *>(external.data), bytes)) {
                external.data = static_cast<Value *>(buffer);
                if (auto *observer = external.observer) {
                    if (auto *account = observer->account())
                        account->release(ownedBytes() - bytes);
                    if (auto *trace = observer->allocationTrace()) {
                        trace->released(old);
                        trace->allocated(buffer, bytes);
                    }
                }
                capacity = uint32_t(n);
            }
        }
    }
    length = n;
}
void DenseElements::erase(AllocationBudget &allocations, size_t offset) {
    auto cells = edit(allocations);
    std::move(cells.begin() + offset + 1, cells.end(), cells.begin() + offset);
    --length;
    // Leave room for ordinary edits at the inline capacity boundary.
    if (capacity > inlineCapacity && length < inlineCapacity - 1) {
        std::array<Value, inlineCapacity> remaining{};
        std::copy_n(cells.begin(), length, remaining.begin());
        releaseOwned();
        std::construct_at(&small, remaining);
        capacity = inlineCapacity;
    }
}
void DenseElements::append(AllocationBudget &allocations, std::span<const Value> values) {
    if (values.empty())
        return;
    reserve(allocations, length + values.size());
    std::uninitialized_copy(values.begin(), values.end(), owned() + length);
    length += values.size();
}
} // namespace rockjs
