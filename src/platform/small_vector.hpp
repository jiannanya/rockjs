#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace rockjs {
// Keep small sequences of trivial values inline and grow their backing as needed.
template<class T, uint32_t inlineCapacity> class SmallVector {
    static_assert(std::is_trivial_v<T> && inlineCapacity > 0);
    union Storage {
        T slots[inlineCapacity]{};
        T *allocated;
    } storage;
    uint32_t count = 0;
    uint32_t capacity = inlineCapacity;

    T *data() { return capacity == inlineCapacity ? storage.slots : storage.allocated; }
    const T *data() const { return capacity == inlineCapacity ? storage.slots : storage.allocated; }
    void release() noexcept {
        if (capacity != inlineCapacity)
            delete[] storage.allocated;
    }
    void grow() {
        constexpr uint64_t maximum = std::min<uint64_t>(UINT32_MAX, SIZE_MAX / sizeof(T));
        const auto next = std::min<uint64_t>(maximum, uint64_t(capacity) * 2);
        if (next == capacity)
            throw std::bad_array_new_length();
        auto slots = std::make_unique_for_overwrite<T[]>(size_t(next));
        std::copy_n(data(), count, slots.get());
        release();
        storage.allocated = slots.release();
        capacity = uint32_t(next);
    }

  public:
    SmallVector() = default;
    ~SmallVector() { release(); }
    SmallVector(const SmallVector &) = delete;
    SmallVector &operator=(const SmallVector &) = delete;
    SmallVector(SmallVector &&other) noexcept
        : storage(std::exchange(other.storage, Storage{})), count(std::exchange(other.count, 0)),
          capacity(std::exchange(other.capacity, inlineCapacity)) {}
    SmallVector &operator=(SmallVector &&other) noexcept {
        if (this != &other) {
            release();
            storage = std::exchange(other.storage, Storage{});
            count = std::exchange(other.count, 0);
            capacity = std::exchange(other.capacity, inlineCapacity);
        }
        return *this;
    }
    size_t size() const { return count; }
    bool empty() const { return count == 0; }
    const T *begin() const { return data(); }
    const T *end() const { return data() + count; }
    auto rbegin() const { return std::make_reverse_iterator(end()); }
    auto rend() const { return std::make_reverse_iterator(begin()); }
    T operator[](size_t i) const { return data()[i]; }
    void set(size_t i, T value) { data()[i] = value; }
    T back() const { return data()[count - 1]; }
    void pop_back() { --count; }
    void push_back(T slot) {
        if (count == capacity)
            grow();
        data()[count++] = slot;
    }
};
} // namespace rockjs
