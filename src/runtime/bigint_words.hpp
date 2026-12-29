#pragma once
#include "platform/memory_account.hpp"
#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <utility>

namespace rockjs {
inline void joinBigIntLimbs(std::span<uint64_t> joined, std::span<const uint32_t> words) {
    const size_t pairs = words.size() / 2;
    if constexpr (std::endian::native == std::endian::little) {
        if (words.size() % 2)
            joined[pairs] = 0;
        if (!words.empty())
            std::memcpy(joined.data(), words.data(), words.size_bytes());
        return;
    }
    for (size_t i = 0; i < pairs; ++i)
        joined[i] = uint64_t(words[2 * i + 1]) << 32 | words[2 * i];
    if (words.size() % 2)
        joined[pairs] = words.back();
}

inline void splitBigIntLimbs(std::span<uint32_t> words, std::span<const uint64_t> joined) {
    if constexpr (std::endian::native == std::endian::little) {
        if (!words.empty())
            std::memcpy(words.data(), joined.data(), words.size_bytes());
        return;
    }
    for (size_t i = 0; i < words.size() / 2; ++i) {
        words[2 * i] = uint32_t(joined[i]);
        words[2 * i + 1] = uint32_t(joined[i] >> 32);
    }
    if (words.size() % 2)
        words.back() = uint32_t(joined[words.size() / 2]);
}

// Four limbs cover the common arithmetic operands without an allocation.
class BigIntWords {
    static constexpr uint32_t inlineCapacity = 4;
    union Storage {
        uint32_t small[inlineCapacity]{};
        struct {
            uint32_t *data;
            MemoryAccount *account;
        } allocated;
        const uint32_t *borrowed;
    } storage;
    uint32_t count = 0;
    uint32_t capacity = inlineCapacity;

    friend class BigInt;
    friend class BigIntView;
    static BigIntWords borrow(std::span<const uint32_t> limbs) {
        assert(!limbs.empty() && limbs.size() <= UINT32_MAX);
        BigIntWords result;
        result.storage.borrowed = limbs.data();
        result.count = uint32_t(limbs.size());
        result.capacity = 0;
        return result;
    }

    void release() noexcept {
        if (capacity > inlineCapacity) {
            if (storage.allocated.account)
                storage.allocated.account->release(ownedBytes());
            delete[] storage.allocated.data;
        }
    }
    void reserve(size_t size) {
        if (size <= capacity)
            return;
        constexpr uint64_t maxCount = std::min<uint64_t>(UINT32_MAX,
            std::numeric_limits<size_t>::max() / sizeof(uint32_t));
        if (size > maxCount)
            throw std::bad_array_new_length();
        const auto grown = std::min(maxCount, uint64_t(capacity) + capacity / 2);
        const auto next = uint32_t(std::max(uint64_t(size), grown));
        auto *account = capacity > inlineCapacity ? storage.allocated.account : activeAccount;
        Reservation charge(account, size_t(next) * sizeof(uint32_t) - ownedBytes());
        auto data = std::make_unique_for_overwrite<uint32_t[]>(next);
        std::copy_n(begin(), count, data.get());
        if (capacity > inlineCapacity)
            delete[] storage.allocated.data;
        storage.allocated = {data.release(), account};
        charge.commit();
        capacity = next;
    }
    void resizeForOverwrite(size_t size) {
        reserve(size);
        count = uint32_t(size);
    }

  public:
    BigIntWords() = default;
    ~BigIntWords() { release(); }
    BigIntWords(const BigIntWords &other) {
        reserve(other.count);
        std::copy_n(other.begin(), other.count, begin());
        count = other.count;
    }
    BigIntWords(BigIntWords &&other) noexcept
        : storage(std::exchange(other.storage, Storage{})), count(std::exchange(other.count, 0)),
          capacity(std::exchange(other.capacity, inlineCapacity)) {}
    BigIntWords &operator=(const BigIntWords &other) {
        if (this != &other)
            *this = BigIntWords(other);
        return *this;
    }
    BigIntWords &operator=(BigIntWords &&other) noexcept {
        if (this != &other) {
            release();
            storage = std::exchange(other.storage, Storage{});
            count = std::exchange(other.count, 0);
            capacity = std::exchange(other.capacity, inlineCapacity);
        }
        return *this;
    }
    size_t size() const { return count; }
    bool empty() const { return !count; }
    uint32_t *begin() {
        assert(capacity);
        return capacity == inlineCapacity ? storage.small : storage.allocated.data;
    }
    const uint32_t *begin() const {
        if (!capacity)
            return storage.borrowed;
        return capacity == inlineCapacity ? storage.small : storage.allocated.data;
    }
    uint32_t *end() { return begin() + count; }
    const uint32_t *end() const { return begin() + count; }
    uint32_t &operator[](size_t i) { return begin()[i]; }
    uint32_t operator[](size_t i) const { return begin()[i]; }
    uint32_t &back() { return (*this)[count - 1]; }
    uint32_t back() const { return (*this)[count - 1]; }
    void push_back(uint32_t word) {
        if (count == capacity)
            reserve(size_t(count) + 1);
        begin()[count++] = word;
    }
    void pop_back() { --count; }
    void resize(size_t size) {
        reserve(size);
        if (size > count)
            std::fill_n(begin() + count, size - count, uint32_t(0));
        count = uint32_t(size);
    }
    size_t ownedBytes() const {
        return capacity > inlineCapacity ? size_t(capacity) * sizeof(uint32_t) : 0;
    }
};
} // namespace rockjs
