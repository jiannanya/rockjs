#include "cli/memory_limit.hpp"
#include "platform/byte_allocation.hpp"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#ifdef _WIN32
#include <malloc.h>
#endif

namespace {
constexpr size_t ordinaryAlignment = alignof(std::max_align_t);

void *systemAllocate(size_t bytes, size_t alignment, bool clear) noexcept {
    if (alignment <= ordinaryAlignment)
        return clear ? std::calloc(bytes, 1) : std::malloc(bytes);
#ifdef _WIN32
    return _aligned_malloc(bytes, alignment);
#else
    void *data = nullptr;
    return posix_memalign(&data, alignment, bytes) ? nullptr : data;
#endif
}

void systemRelease(void *block, size_t alignment) noexcept {
#ifdef _WIN32
    if (alignment > ordinaryAlignment)
        return _aligned_free(block);
#endif
    std::free(block);
}

// Track requested live bytes independently of malloc size classes. The table
// uses the C allocator directly, so recording an allocation cannot recurse
// through operator new. Foreign pointers (e.g. pre-option argv storage) need
// neither a prefix nor a special deallocator.
class Ledger {
    struct Entry {
        void *address;
        size_t bytes;
    };
    Entry *table = nullptr;
    size_t count = 0, capacity = 0;
    size_t remaining;
    std::mutex lock;

    size_t bucket(const void *address) const noexcept {
        auto bits = reinterpret_cast<uintptr_t>(address) >> 3;
        bits ^= bits >> 17;
        bits *= uintptr_t(0x9e3779b1);
        return (bits ^ (bits >> 16)) & (capacity - 1);
    }
    size_t next(size_t index) const noexcept { return (index + 1) & (capacity - 1); }
    size_t find(const void *address) const noexcept {
        auto index = bucket(address);
        while (table[index].address && table[index].address != address)
            index = next(index);
        return index;
    }
    bool ensureSpace() noexcept {
        if (count < capacity - capacity / 4)
            return true;
        if (capacity > SIZE_MAX / sizeof(Entry) / 2)
            return false;
        const auto expanded = capacity ? capacity * 2 : 64;
        auto *entries = static_cast<Entry *>(std::calloc(expanded, sizeof(Entry)));
        if (!entries)
            return false;
        auto *prior = table;
        const auto previous = capacity;
        table = entries;
        capacity = expanded;
        for (size_t i = 0; i < previous; ++i)
            if (prior[i].address)
                table[find(prior[i].address)] = prior[i];
        std::free(prior);
        return true;
    }
    void erase(size_t hole) noexcept {
        // Shift keys whose original search would encounter the empty bucket.
        for (auto i = next(hole); table[i].address; i = next(i)) {
            const auto origin = bucket(table[i].address);
            if (((hole - origin) & (capacity - 1)) < ((i - origin) & (capacity - 1))) {
                table[hole] = table[i];
                hole = i;
            }
        }
        table[hole] = {};
        --count;
    }

  public:
    explicit Ledger(size_t bytes) : remaining(bytes) {}
    void *obtain(void *old, size_t bytes, size_t alignment, bool clear) noexcept {
        std::lock_guard guard(lock);
        size_t index = 0, oldBytes = 0;
        if (old && capacity) {
            index = find(old);
            oldBytes = table[index].bytes;
        }
        if (bytes > remaining + oldBytes || (!oldBytes && !ensureSpace()))
            return nullptr;
        auto *result = old ? std::realloc(old, bytes) : systemAllocate(bytes, alignment, clear);
        if (!result)
            return nullptr;
        if (oldBytes)
            erase(index);
        const auto slot = find(result);
        assert(!table[slot].address);
        table[slot] = {result, bytes};
        ++count;
        remaining = remaining + oldBytes - bytes;
        return result;
    }
    void release(void *address, size_t alignment) noexcept {
        if (!address)
            return;
        {
            std::lock_guard guard(lock);
            if (capacity) {
                const auto index = find(address);
                if (table[index].address) {
                    remaining += table[index].bytes;
                    erase(index);
                }
            }
        }
        systemRelease(address, alignment);
    }
};

Ledger *ledger = nullptr;

void *allocate(size_t bytes, size_t alignment) {
    bytes = std::max(bytes, size_t(1));
    for (;;) {
        void *data = ledger ? ledger->obtain(nullptr, bytes, alignment, false)
                            : systemAllocate(bytes, alignment, false);
        if (data)
            return data;
        if (auto handler = std::get_new_handler())
            handler();
        else
            throw std::bad_alloc();
    }
}
void *tryAllocate(size_t bytes, size_t alignment) noexcept {
    try {
        return allocate(bytes, alignment);
    } catch (...) {
        return nullptr;
    }
}
void release(void *address, size_t alignment) noexcept {
    if (ledger) [[unlikely]]
        ledger->release(address, alignment);
    else
        systemRelease(address, alignment);
}

class LimitedScratch final : public std::pmr::memory_resource {
    void *do_allocate(size_t bytes, size_t alignment) override { return ::allocate(bytes, alignment); }
    void do_deallocate(void *data, size_t, size_t alignment) override { ::release(data, alignment); }
    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override { return this == &other; }
};
} // namespace

namespace rockjs {
bool parseMemoryLimit(const char *argument, size_t &bytes) noexcept {
    char *end;
    auto number = std::strtod(argument, &end);
    if (end == argument)
        return false;
    switch (*end) {
    case 0: break;
    case 'K': case 'k': number *= 1024; break;
    case 'M': number *= 1024 * 1024; break;
    case 'G': number *= 1024 * 1024 * 1024; break;
    default: return false;
    }
    // A zero limit disables accounting. Avoid out-of-range floating point casts.
    bytes = number > 0 && number < std::ldexp(1.0, std::numeric_limits<size_t>::digits) ? size_t(number) : 0;
    return true;
}

void setProcessMemoryLimit(size_t bytes) {
    if (!bytes)
        return;
    assert(!ledger);
    // Keep the ledger alive through process and worker teardown.
    alignas(Ledger) static std::byte storage[sizeof(Ledger)];
    alignas(LimitedScratch) static std::byte scratch[sizeof(LimitedScratch)];
    static auto *resource = std::construct_at(reinterpret_cast<LimitedScratch *>(scratch));
    static const allocation::Policy hooks{
        [](void *p, size_t n, bool clear) noexcept {
            return ledger->obtain(p, std::max(n, size_t(1)), ordinaryAlignment, clear);
        },
        [](void *p) noexcept { ledger->release(p, ordinaryAlignment); },
        resource,
    };
    ledger = std::construct_at(reinterpret_cast<Ledger *>(storage), bytes);
    allocation::policy = &hooks;
}
} // namespace rockjs

// These replacements are linked only into the command-line executable.
void *operator new(size_t n) { return allocate(n, ordinaryAlignment); }
void *operator new[](size_t n) { return allocate(n, ordinaryAlignment); }
void *operator new(size_t n, std::align_val_t a) { return allocate(n, size_t(a)); }
void *operator new[](size_t n, std::align_val_t a) { return allocate(n, size_t(a)); }
void *operator new(size_t n, const std::nothrow_t &) noexcept { return tryAllocate(n, ordinaryAlignment); }
void *operator new[](size_t n, const std::nothrow_t &) noexcept { return tryAllocate(n, ordinaryAlignment); }
void *operator new(size_t n, std::align_val_t a, const std::nothrow_t &) noexcept { return tryAllocate(n, size_t(a)); }
void *operator new[](size_t n, std::align_val_t a, const std::nothrow_t &) noexcept { return tryAllocate(n, size_t(a)); }
void operator delete(void *p, const std::nothrow_t &) noexcept { release(p, ordinaryAlignment); }
void operator delete[](void *p, const std::nothrow_t &) noexcept { release(p, ordinaryAlignment); }
void operator delete(void *p, std::align_val_t a, const std::nothrow_t &) noexcept { release(p, size_t(a)); }
void operator delete[](void *p, std::align_val_t a, const std::nothrow_t &) noexcept { release(p, size_t(a)); }
void operator delete(void *p) noexcept { release(p, ordinaryAlignment); }
void operator delete[](void *p) noexcept { release(p, ordinaryAlignment); }
void operator delete(void *p, size_t) noexcept { release(p, ordinaryAlignment); }
void operator delete[](void *p, size_t) noexcept { release(p, ordinaryAlignment); }
void operator delete(void *p, std::align_val_t a) noexcept { release(p, size_t(a)); }
void operator delete[](void *p, std::align_val_t a) noexcept { release(p, size_t(a)); }
void operator delete(void *p, size_t, std::align_val_t a) noexcept { release(p, size_t(a)); }
void operator delete[](void *p, size_t, std::align_val_t a) noexcept { release(p, size_t(a)); }
