#include "runtime/elements.hpp"
#include <cassert>
#include <cstring>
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
    bool optionalGrowth = false;
    if (capacity > inlineCapacity && external.front) {
        const auto reclaimed = external.front;
        compactFront(length);
        if (n <= capacity) {
            // An exactly sized queue rotating one item at a time would
            // otherwise move the entire live range on every push. Leave
            // modest slack only when compaction reclaimed very little.
            // Compare against the live size so the slack itself cannot
            // raise the threshold and cause a second expansion.
            if (n < 128 || reclaimed >= n / 64 || capacityHint <= capacity)
                return;
            optionalGrowth = true;
        }
    }
    const auto extra = optionalGrowth ? capacity / 64 : capacity / 2;
    size_t growth = capacity + std::min(extra, UINT32_MAX - capacity);
    size_t next = std::max(n, std::min(growth, capacityHint));
    if (next > std::numeric_limits<size_t>::max() / sizeof(Value))
        throw std::bad_array_new_length();
    const auto bytes = next * sizeof(Value);
    // Let the allocator grow the private backing in place when possible.
    // Inline cells and shared literals keep their backing while we copy.
    const bool exterior = capacity > inlineCapacity;
    auto *trace = allocations.allocationTrace();
    const auto increase = bytes - ownedBytes();
    Reservation charge(allocations.account(), optionalGrowth ? 0 : increase);
    if (optionalGrowth && !charge.tryExtend(increase))
        return;
    const auto previous = exterior && trace ? reinterpret_cast<uintptr_t>(external.data) : 0;
    auto *buffer = static_cast<Value *>(exterior ? allocation::resize(const_cast<Value *>(external.data), bytes)
                                                : allocation::allocate(bytes));
    if (!buffer) {
        if (optionalGrowth)
            return;
        throw std::bad_alloc();
    }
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
    if (n < length && oversized(n))
        shrink(n);
    length = n;
}
void DenseElements::compactFront(size_t keep) {
    auto *base = const_cast<Value *>(allocationBase());
    std::memmove(base, external.data, keep * sizeof(Value));
    capacity += external.front;
    external.data = base;
    external.front = 0;
}
void DenseElements::removeFront(size_t count) {
    assert(count && count <= length);
    const uint32_t remaining = length - uint32_t(count);
    if (!remaining) {
        clear();
    } else if (remaining <= inlineCapacity) {
        std::array<Value, inlineCapacity> kept{};
        std::copy_n(data() + count, remaining, kept.data());
        releaseOwned();
        std::construct_at(&small, kept);
        capacity = inlineCapacity;
    } else {
        // Borrowed literals only need to advance their view. Their owner
        // stays live and a later write will detach the remaining elements.
        external.data += count;
        if (!borrowed()) {
            external.front += uint32_t(count);
            capacity -= uint32_t(count);
            if (oversized(remaining))
                shrink(remaining);
        }
    }
    length = remaining;
}
bool DenseElements::reuseFront(std::span<const Value> items) {
    if (capacity <= inlineCapacity || items.size() > external.front)
        return false;
    const auto count = uint32_t(items.size());
    external.data -= count;
    external.front -= count;
    capacity += count;
    length += count;
    std::copy(items.begin(), items.end(), owned());
    return true;
}
void DenseElements::shrink(size_t n) {
    if (n <= inlineCapacity) {
        std::array<Value, inlineCapacity> kept{};
        std::copy_n(data(), n, kept.data());
        releaseOwned();
        std::construct_at(&small, kept);
        capacity = inlineCapacity;
    } else {
        if (external.front)
            compactFront(n);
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
void DenseElements::append(AllocationBudget &allocations, std::span<const Value> values,
                           size_t capacityHint) {
    if (values.empty())
        return;
    const size_t required = length + values.size();
    if (required > capacity)
        ensureWritable(allocations, required, capacityHint);
    std::uninitialized_copy(values.begin(), values.end(), owned() + length);
    length += values.size();
}
} // namespace rockjs
