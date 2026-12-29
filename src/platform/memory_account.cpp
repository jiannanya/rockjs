#include "platform/memory_account.hpp"
#include "rockjs/engine.hpp"
#include "platform/transient_memory.hpp"
#include <algorithm>
#include <cassert>

namespace rockjs {
constinit thread_local MemoryAccount *activeAccount = nullptr;

MemoryAccount::MemoryAccount(const RunOptions &options, StartupStorage *startup)
    : upstream(options.memoryResource ? options.memoryResource : systemTransientMemory()),
      initial(!options.memoryResource && startup ? startup->bytes : nullptr), available(initial ? initialSize : 0),
      limit(options.memoryLimit) {}

MemoryAccount::~MemoryAccount() {
    assert(!used);
}
void MemoryAccount::setLimit(size_t bytes) {
    auto lock = guard();
    if (bytes && bytes < used)
        throw MemoryLimitExceeded();
    limit = bytes;
}
void MemoryAccount::checkAvailable(size_t bytes) const {
    auto lock = guard();
    if (limit && bytes > limit - used)
        throw MemoryLimitExceeded();
}
bool MemoryAccount::add(size_t bytes) {
    if (bytes > (limit ? limit : SIZE_MAX) - used)
        return false;
    used += bytes;
    peak = std::max(peak, used);
    return true;
}
bool MemoryAccount::tryReserve(size_t bytes) {
    if (shared) [[unlikely]] {
        std::lock_guard lock(mutex);
        return add(bytes);
    }
    return add(bytes);
}
void MemoryAccount::reserve(size_t bytes) {
    if (!tryReserve(bytes))
        throw MemoryLimitExceeded();
}
void MemoryAccount::release(size_t bytes) noexcept {
    if (shared) [[unlikely]] {
        std::lock_guard lock(mutex);
        assert(bytes <= used);
        used -= bytes;
        return;
    }
    assert(bytes <= used);
    used -= bytes;
}
void MemoryAccount::report(MemoryUsage &usage) const {
    auto lock = guard();
    usage.allocatedBytes = used;
    usage.peakAllocatedBytes = peak;
    usage.memoryLimit = limit;
}
void *MemoryAccount::do_allocate(size_t bytes, size_t alignment) {
    Reservation charge(this, bytes);
    if (!shared && bytes <= 128 && bytes && alignment <= alignof(std::max_align_t)) {
        if (bytes <= available) {
            available = (available - bytes) & ~(alignment - 1);
            charge.commit();
            return initial + available;
        }
    }
    void *result = upstream->allocate(bytes, alignment);
    charge.commit();
    return result;
}
void MemoryAccount::do_deallocate(void *address, size_t bytes, size_t alignment) {
    if (!initial || reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(initial) >= initialSize)
        upstream->deallocate(address, bytes, alignment);
    release(bytes);
}
} // namespace rockjs
