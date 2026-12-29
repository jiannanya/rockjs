#include "platform/byte_allocation.hpp"
#include "platform/memory_account.hpp"
#include "platform/transient_memory.hpp"
#include <cstddef>
#include <new>
#if defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#elif defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#endif

namespace rockjs {
#if defined(_WIN32) || defined(MAP_ANONYMOUS)
namespace {
class TransientPages final : public std::pmr::memory_resource {
    static bool usePages(size_t bytes, size_t alignment) {
        return bytes >= 8192 && alignment <= alignof(std::max_align_t);
    }
    void *do_allocate(size_t bytes, size_t alignment) override {
        if (!usePages(bytes, alignment))
            return std::pmr::new_delete_resource()->allocate(bytes, alignment);
#if defined(_WIN32)
        if (auto *block = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))
            return block;
#else
        auto *block = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (block != MAP_FAILED)
            return block;
#endif
        throw std::bad_alloc();
    }
    void do_deallocate(void *block, size_t bytes, size_t alignment) override {
        if (!usePages(bytes, alignment)) {
            std::pmr::new_delete_resource()->deallocate(block, bytes, alignment);
            return;
        }
#if defined(_WIN32)
        VirtualFree(block, 0, MEM_RELEASE);
#else
        munmap(block, bytes);
#endif
    }
    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override {
        return this == &other;
    }
};
} // namespace
#endif

void releaseUnusedPages() {
#if defined(__APPLE__)
    malloc_zone_pressure_relief(nullptr, 0);
#elif defined(__GLIBC__)
    malloc_trim(0);
#endif
}

std::pmr::memory_resource *transientMemory() {
    if (activeAccount) [[unlikely]]
        return activeAccount;
    return systemTransientMemory();
}
std::pmr::memory_resource *systemTransientMemory() {
    if (allocation::policy) [[unlikely]]
        return allocation::policy->scratch;
#if defined(_WIN32) || defined(MAP_ANONYMOUS)
    static TransientPages resource;
    return &resource;
#else
    return std::pmr::new_delete_resource();
#endif
}
} // namespace rockjs
