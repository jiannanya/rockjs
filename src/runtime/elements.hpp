#pragma once
#include "platform/byte_allocation.hpp"
#include "runtime/tagged_value.hpp"
#include "runtime/allocation_budget.hpp"
#include "runtime/allocation_trace.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <span>
#include <type_traits>

namespace rockjs {
// Ordinary records typically fit inline. Immutable array literal storage is shared
// until the first write. Objects stay at a fixed address for their entire lifetime.
class DenseElements {
    static_assert(std::is_trivially_copyable_v<Value> && std::is_nothrow_copy_constructible_v<Value>);
    static_assert(alignof(Value) <= alignof(std::max_align_t));
    static constexpr size_t inlineCapacity = 3;
    struct External {
        const Value *data;
        union {
            Cell *owner;
            AllocationBudget *observer;
        };
    };
    union {
        std::array<Value, inlineCapacity> small{};
        External external;
    };
    uint32_t length = 0, capacity = inlineCapacity;
    const Value *data() const {
        return capacity == inlineCapacity ? small.data() : external.data;
    }
    Value *owned() {
        // Only private storage reaches this accessor. Shared literal storage detaches first.
        return const_cast<Value *>(data());
    }
    void releaseOwned() {
        if (capacity > inlineCapacity) {
            if (external.observer) [[unlikely]] {
                if (auto *trace = external.observer->allocationTrace())
                    trace->released(external.data);
                if (auto *account = external.observer->account())
                    account->release(ownedBytes());
            }
            allocation::release(const_cast<Value *>(external.data));
        }
    }
    void shrink(size_t n);
    bool oversized(size_t size) const {
        return capacity >= 4096 && size <= capacity / 8;
    }
    void ensureWritable(AllocationBudget &, size_t required, size_t capacityHint = UINT32_MAX);

  public:
    struct FreeBuffer {
        void operator()(Value *data) const noexcept { allocation::release(data); }
    };
    using Buffer = std::unique_ptr<Value, FreeBuffer>;

    DenseElements() = default;
    ~DenseElements() {
        releaseOwned();
    }
    DenseElements(const DenseElements &) = delete;
    DenseElements &operator=(const DenseElements &) = delete;
    std::span<const Value> view() const {
        return {data(), length};
    }
    std::span<Value> edit(AllocationBudget &allocations) {
        if (borrowed())
            ensureWritable(allocations, length);
        return {owned(), length};
    }
    const Value &operator[](size_t i) const {
        return data()[i];
    }
    const Value &back() const {
        return data()[length - 1];
    }
    const Value *begin() const {
        return data();
    }
    const Value *end() const {
        return data() + length;
    }
    size_t size() const {
        return length;
    }
    bool empty() const {
        return !length;
    }
    bool borrowed() const {
        return capacity == 0;
    }
    size_t ownedBytes() const {
        return capacity > inlineCapacity ? size_t(capacity) * sizeof(Value) : 0;
    }
    Cell *literalOwner() const { return external.owner; }
    static Buffer makeBuffer(size_t count);
    static Buffer copyBuffer(std::span<const Value>);
    void adoptBuffer(AllocationBudget &, Buffer, uint32_t count);
    void shareLiteral(std::span<const Value> values, Cell &owner);
    void reserve(AllocationBudget &allocations, size_t n) {
        if (n > capacity)
            ensureWritable(allocations, n);
    }
    template <class Generator> void initialize(AllocationBudget &allocations, size_t count, Generator &&make) {
        assert(empty() && !borrowed());
        reserve(allocations, count);
        auto *destination = owned();
        for (size_t i = 0; i < count; ++i)
            std::construct_at(destination + i, make(i));
        length = uint32_t(count);
    }
    std::span<Value> overwrite(AllocationBudget &allocations, size_t n) {
        if (n > capacity || borrowed())
            ensureWritable(allocations, n);
        if (n > length)
            std::uninitialized_fill_n(owned() + length, n - length, Value{});
        length = n;
        return {owned(), n};
    }
    void resize(AllocationBudget &, size_t n, Value fill = {});
    // Finished builders can release substantial slack without making
    // incremental appends pay for a reallocation after every resize.
    void trimExcess() {
        if (capacity >= 1024 && capacity - length > length / 4)
            shrink(length);
    }
    void clear() {
        if (capacity != inlineCapacity) {
            releaseOwned();
            std::construct_at(&small);
            capacity = inlineCapacity;
        }
        length = 0;
    }
    void push_back(AllocationBudget &allocations, Value value, size_t capacityHint = UINT32_MAX) {
        if (length == capacity || borrowed())
            ensureWritable(allocations, size_t(length) + 1, capacityHint);
        std::construct_at(owned() + length, value);
        ++length;
    }
    void pop_back(AllocationBudget &allocations) {
        if (oversized(length - 1)) [[unlikely]]
            resize(allocations, length - 1);
        else
            --length;
    }
    void erase(AllocationBudget &, size_t offset);
    void append(AllocationBudget &, std::span<const Value> values);
    template <typename It> void assign(AllocationBudget &allocations, It first, It last) {
        size_t n = first == last ? 0 : size_t(last - first);
        if (n > capacity || borrowed())
            ensureWritable(allocations, n);
        if (n)
            std::uninitialized_copy_n(first, n, owned());
        length = n;
    }
};
} // namespace rockjs
