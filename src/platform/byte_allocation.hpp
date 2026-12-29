#pragma once

#include <cstddef>
#include <cstdlib>
#include <memory_resource>

namespace rockjs::allocation {
// Standalone hosts may install an allocation policy before creating any VM
// or worker. An embedding library never replaces the application's allocator.
struct Policy {
    void *(*resize)(void *, size_t, bool) noexcept;
    void (*release)(void *) noexcept;
    std::pmr::memory_resource *scratch;
};
inline const Policy *policy = nullptr;

inline void *allocate(size_t bytes) noexcept {
    if (policy) [[unlikely]]
        return policy->resize(nullptr, bytes, false);
    return std::malloc(bytes);
}
inline void *zeroed(size_t bytes) noexcept {
    if (policy) [[unlikely]]
        return policy->resize(nullptr, bytes, true);
    return std::calloc(bytes, 1);
}
inline void *resize(void *previous, size_t bytes) noexcept {
    if (policy) [[unlikely]]
        return policy->resize(previous, bytes, false);
    return std::realloc(previous, bytes);
}
inline void release(void *block) noexcept {
    if (policy) [[unlikely]]
        policy->release(block);
    else
        std::free(block);
}
} // namespace rockjs::allocation
